// XeGfxIntelFramebuffer: Apple's IONDRVFramebuffer under a class name with "Intel" in it. CoreDisplay picks the GPU
// vendor from the IOFramebuffer class name, and IONDRVFramebuffer reads as no vendor, which turns IOPresentment off
// for WindowServer (I-108). Lives in the AuxKC because IONDRVSupport is in the system collection.
// <wtl> fork: nvgfx | author: watchthelight </wtl>
#include <IOKit/ndrvsupport/IONDRVFramebuffer.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#ifndef detailedTimingModeID
#define detailedTimingModeID __reservedA[0]
#endif
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include "../xegfx_boot.h"
#include "xifb_backlight.h"
#include "xifb_mtl_mode.h"
#include "xifb_mtl_scanout.h"
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <mach/mach_time.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>

#define XIFBLOG(fmt, ...) IOLog("XeGfxIntelFB: " fmt "\n", ##__VA_ARGS__)

// Boot guard as in NMIntelFB: each start counts in NVRAM, 120 s of uptime after start clears it, and two counted starts
// in a row make probe decline so IONDRVFramebuffer drives the panel again. Explicit Arc boots may bypass the guard
// with -xeintelfbnoguard. Boot-arg -xeintelfboff declines always.
#define XIFB_GUARD_VAR "xeintelfb-starts"
static bool xifbGuardEnabled()
{
    int bypass = 0;
    return !PE_parse_boot_argn("-xeintelfbnoguard", &bypass, sizeof bypass);
}

// About This Mac shows "model" followed by the VRAM size; name the chip generation and graphics architecture
static const char *xifbModelName(uint16_t dev)
{
    switch (dev) {
    case 0x7d67: case 0x7d41: return "Intel Arrow Lake Xe-LPG";
    case 0x7d51: case 0x7dd1: return "Intel Arrow Lake Xe-LPG+";
    case 0x7d40: case 0x7d45: case 0x7d55: case 0x7dd5: return "Intel Meteor Lake Xe-LPG";
    default: return "Intel Xe Graphics";
    }
}
static unsigned xifbGuardStarts(IORegistryEntry *o)
{
    OSObject *v = o->copyProperty(XIFB_GUARD_VAR); OSData *d = OSDynamicCast(OSData, v);
    unsigned n = (d && d->getLength() >= 1) ? *(const unsigned char *)d->getBytesNoCopy() : 0;
    if (v) v->release();
    return n;
}
static bool xifbGuardTripped()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return false;
    bool t = xifbGuardStarts(o) >= 2; o->release(); return t;
}
static void xifbGuardCount()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    unsigned char n = (unsigned char)(xifbGuardStarts(o) + 1);
    if (OSData *d = OSData::withBytes(&n, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard: start %u without WindowServer so far (off after 2)", n); d->release(); }
    o->release();
}
static void xifbGuardClear()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    // removeProperty did not reach NVRAM (N-283); a zero count does, the same way the count itself is written
    // every start arms its own clear: a once-per-boot clear left a second start of the same boot counted (I-141)
    unsigned char z = 0;
    if (OSData *d = OSData::withBytes(&z, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard cleared: still up 120 s after start"); d->release(); }
    o->release();
}

// kmutil places a kext in a kernel collection only with a _kmod_info symbol (Xcode generates it; this build does not)
#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(org.watchthelight.XeGfxIntelFB, "0.27", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }


// The panel's EDID over the eDP AUX channel (AUX A, display version 14 layout), which the firmware left powered for
// its own modeset. Without it macOS sees "Unknown Display" and none of the panel's overrides (name, HiDPI sizes) apply.
#define XIFB_AUX_CTL  0x64010
#define XIFB_AUX_DATA 0x64014
static volatile uint32_t *gRegs;
static uint32_t xr(uint32_t o) { return gRegs[o / 4]; }
static void xw(uint32_t o, uint32_t v) { gRegs[o / 4] = v; }
static int xifbAux(const uint8_t *tx, int ntx, uint8_t *rx, int nrx, volatile uint32_t *bar = nullptr)
{
    if (!bar) bar = gRegs;
    const auto rd = [bar](uint32_t reg) { return bar[reg / 4]; };
    const auto wr = [bar](uint32_t reg, uint32_t value) { bar[reg / 4] = value; };
    for (int i = 0; i < 100 && (rd(XIFB_AUX_CTL) & (1u << 31)); i++) IODelay(100);
    if (rd(XIFB_AUX_CTL) & (1u << 31)) return -1;
    for (int i = 0; i < ntx; i += 4) {
        uint32_t v = 0;
        for (int j = 0; j < 4 && i + j < ntx; j++) v |= (uint32_t)tx[i + j] << (24 - 8 * j);
        wr(XIFB_AUX_DATA + i, v);
    }
    // send busy, done, irq, timeout/receive error clears, max timeout, size, sync pulses 18 and 32, power request kept
    uint32_t ctl = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28) | (3u << 26) | (1u << 25) | ((uint32_t)ntx << 20) |
                   ((18u - 1) << 5) | (32u - 1) | (1u << 19);
    wr(XIFB_AUX_CTL, ctl);
    uint32_t st = 0;
    for (int i = 0; i < 200; i++) { st = rd(XIFB_AUX_CTL); if (!(st & (1u << 31))) break; IODelay(50); }
    wr(XIFB_AUX_CTL, st | (1u << 30) | (1u << 28) | (1u << 25));
    if ((st & (1u << 31)) || (st & ((1u << 28) | (1u << 25)))) return -1;
    int n = (st >> 20) & 0x1f; if (n > nrx) n = nrx;
    for (int i = 0; i < n; i++) rx[i] = (uint8_t)(rd(XIFB_AUX_DATA + (i & ~3)) >> (24 - 8 * (i & 3)));
    return n;
}
// one I2C-over-AUX transfer to the EDID address 0x50, retried while the sink defers
static int xifbI2c(uint8_t req, const uint8_t *data, int nd, uint8_t *rx, int nrx)
{
    uint8_t tx[20] = { (uint8_t)(req << 4), 0, 0x50, (uint8_t)(nd ? nd - 1 : (nrx > 1 ? nrx - 2 : 0)) };
    int ntx = (nd || nrx > 1) ? 4 : 3;
    for (int i = 0; i < nd; i++) tx[ntx++] = data[i];
    for (int t = 0; t < 7; t++) {
        int n = xifbAux(tx, ntx, rx, nrx);
        if (n >= 1 && !(rx[0] & 0xf0)) return n;
        IODelay(500);
    }
    return -1;
}
static bool xifbReadEdid(uint8_t *edid, int *len)
{
    uint8_t off = 0, rx[17];
    if (xifbI2c(0x4, &off, 1, rx, 1) < 1) return false;    // write, middle of transaction: offset 0
    int want = 128;
    for (int pos = 0; pos < want; pos += 16) {
        if (xifbI2c(0x5, nullptr, 0, rx, 17) != 17) return false;
        bcopy(rx + 1, edid + pos, 16);
        if (pos == 112) want = edid[126] ? 256 : 128;       // base block plus at most one extension (no segment pointer)
    }
    xifbI2c(0x1, nullptr, 0, rx, 1);                        // stop
    static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (memcmp(edid, hdr, 8)) return false;
    for (int b = 0; b < want; b += 128) { uint8_t c = 0; for (int i = 0; i < 128; i++) c += edid[b + i]; if (c) return false; }
    *len = want;
    return true;
}
// Port A PHY message bus, matching the write/read and reset sequence of ArcPanelC10.hpp.
static bool xifbC10Byte(uint16_t address, uint8_t &value, bool write = false, volatile uint32_t *bar = nullptr, unsigned slice = 0)
{
    if (!bar) bar = gRegs;
    const uint32_t command = 0x64040 + 4 * slice, response = 0x64048 + 4 * slice;
    const auto rd = [bar](uint32_t reg) { return bar[reg / 4]; };
    const auto wr = [bar](uint32_t reg, uint32_t value) { bar[reg / 4] = value; };
    constexpr uint32_t pending = 1u << 31, ready = 1u << 31, error = 1u << 15, reset = 1u << 15;
    for (unsigned i = 0; i < 100 && (rd(command) & pending); ++i) IODelay(10);
    if (rd(command) & pending) return false;
    wr(response, ready | error);
    wr(command, pending | ((write ? 2u : 3u) << 27) | (write ? (uint32_t)value << 16 : 0) | address);
    for (unsigned i = 0; i < 100 && ((rd(command) & pending) || !(rd(response) & ready)); ++i) IODelay(10);
    const uint32_t reply = rd(response);
    const bool complete = !(rd(command) & pending) && (reply & ready);
    wr(response, ready | error);
    wr(command, reset);
    for (unsigned i = 0; i < 100 && (rd(command) & reset); ++i) IODelay(10);
    if (!complete || (rd(command) & reset) || (reply & error) || ((reply >> 27) & 0xfu) != (write ? 5u : 4u))
        return false;
    if (!write) value = static_cast<uint8_t>(reply >> 16);
    return true;
}

static const char *xifbC10ReadPll(XifbC10Pll &state)
{
    // Do not take the port out of a low-power state to perform a diagnostic read.
    if ((xr(0x45504) & 0x4000000bu) || ((xr(0x60800) | xr(0x60900)) & (1u << 31)) ||
        (xr(0x60840) & 0xe0000000u) || (xr(0x60940) & 0xf0000000u))
        return "display in PSR or deep sleep";

    constexpr uint32_t timer = 0x640d8, timerMask = 0xffffff;
    constexpr uint16_t controlReg = 0xc70;
    constexpr uint8_t access = 1u << 2, update = 1u;
    const uint32_t savedTimer = xr(timer);
    xw(timer, (savedTimer & ~timerMask) | 0xa000u);
    uint8_t control = 0;
    const bool saved = xifbC10Byte(controlReg, control);
    const bool changeAccess = saved && !(control & access);
    uint8_t readControl = (control | access) & ~update;
    bool ok = saved && (!changeAccess || xifbC10Byte(controlReg, readControl, true));
    for (unsigned i = 0; ok && i < 20; ++i)
        ok = xifbC10Byte(static_cast<uint16_t>(0xc00 + i), state.pll[i]);
    ok = ok && xifbC10Byte(0xc20, state.common) && xifbC10Byte(0xc30, state.tx);
    if (changeAccess) {
        control &= ~update;
        ok = xifbC10Byte(controlReg, control, true) && ok;
    }
    xw(timer, savedTimer);
    return ok ? nullptr : "C10 mailbox read or access restore failed";
}

// Native DPCD transactions over AUX A, used by discovery and link training.
static bool xifbDpcdTransfer(volatile uint32_t *bar, uint32_t addr, uint8_t *out, const uint8_t *in, int n)
{
    if (!bar || (!out && !in) || n <= 0 || n > 16) return false;
    uint8_t tx[20] = {
        static_cast<uint8_t>((in ? 0x80u : 0x90u) | ((addr >> 16) & 0x0fu)),
        static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr), static_cast<uint8_t>(n - 1)
    };
    if (in) bcopy(in, tx + 4, n);
    uint8_t rx[17];
    for (int i = 0; i < 7; ++i) {
        const int got = xifbAux(tx, in ? 4 + n : 4, rx, in ? 2 : n + 1, bar);
        const bool complete = in ? (got == 1 || (got == 2 && rx[1] == n)) : got == n + 1;
        if (complete && !(rx[0] & 0xf0u)) {
            if (out) bcopy(rx + 1, out, n);
            return true;
        }
        if (got > 0 && (rx[0] & 0xf0u) == 0x10u) return false; // Native NACK.
        IODelay(400);
    }
    return false;
}

static bool xifbDpcdRead(uint32_t addr, uint8_t *out, int n)
{
    return xifbDpcdTransfer(gRegs, addr, out, nullptr, n);
}

static uint32_t xifbMeasureHz(volatile uint32_t *bar = nullptr);

class XifbMtlPort {
    volatile uint32_t *fBar;

public:
    explicit XifbMtlPort(volatile uint32_t *bar) : fBar(bar) {}
    uint32_t read(uint32_t reg) { return fBar[reg / 4]; }
    void write(uint32_t reg, uint32_t val) { fBar[reg / 4] = val; }
    void delay(unsigned us) {
        if (us >= 1000 && !(us % 1000)) IOSleep(us / 1000);
        else IODelay(us);
    }
    bool wait(uint32_t reg, uint32_t mask, uint32_t expected, unsigned us) {
        for (unsigned elapsed = 0; elapsed < us; elapsed += 10) {
            if ((read(reg) & mask) == expected) return true;
            IODelay(10);
        }
        return (read(reg) & mask) == expected;
    }
    bool waitVblank() {
        const uint32_t frame = read(0x70040);
        for (unsigned i = 0; i < 500; ++i) {
            if (read(0x70040) != frame) return true;
            IODelay(100);
        }
        return false;
    }
    uint32_t refresh16() { return xifbMeasureHz(fBar); }
    void modesetFailure(const char *stage, unsigned detail = 0) {
        XIFBLOG("Display14 failed at %s (%u): pipe=%#x ddi=%#x d2d=%#x cdclk=%#x pll=%#x demand=%#x/%#x",
                stage, detail, read(0x70008), read(0x64000), read(0x64004), read(0x46000), read(0x46070),
                read(0x45230), read(0x45234));
    }
    bool phy(uint16_t address, uint8_t &value, bool out) {
        return xifbC10Byte(address, value, out, fBar);
    }
    bool phyWrite(uint16_t address, uint8_t value) { return phy(address, value, true); }
    bool auxRead(uint32_t address, uint8_t *bytes, int length) {
        return xifbDpcdTransfer(fBar, address, bytes, nullptr, length);
    }
    bool auxWrite(uint32_t address, const uint8_t *bytes, int length) {
        return xifbDpcdTransfer(fBar, address, nullptr, bytes, length);
    }
    void linkTrainingConfig(unsigned rate, int rateIdx, uint8_t bw, uint8_t lanes, uint8_t downspread, uint8_t dsc) {
        XIFBLOG("Display14 train start %u kHz: rateIdx=%d bw=%02x lanes=%02x ds=%02x dsc=%02x "
                "func=%#x tp=%#x ddi=%#x b1=%#x clk=%#x valf=%u",
                rate, rateIdx, bw, lanes, downspread, dsc,
                read(0x60400), read(0x60540), read(0x64000), read(0x64004), read(0x640e0), read(0x64030));
    }
    void linkTrainingSample(unsigned rate, unsigned tps, unsigned attempt, bool ok,
                            const uint8_t (&status)[6], const uint8_t (&levels)[4]) {
        XIFBLOG("Display14 train %u kHz TPS %#x attempt %u: AUX=%d status=%02x%02x%02x%02x%02x%02x "
                "levels=%02x%02x%02x%02x func=%#x tx=%#x b1=%#x b2=%#x valfreq=%u",
                rate, tps, attempt, ok, status[0], status[1], status[2], status[3], status[4], status[5],
                levels[0], levels[1], levels[2], levels[3],
                read(0x60400), read(0x60540), read(0x64004), read(0x64008), read(0x64030));
    }
    bool setLevels(const uint8_t (&levels)[4]) {
        // MTL C10 DP 1.4 training taps from ArcPanelC10.hpp. Program the
        // transmitter before acknowledging corresponding levels to the sink.
        constexpr uint8_t main[4][4] = {{26, 33, 38, 43}, {39, 45, 46}, {46, 55}, {62}};
        constexpr uint8_t post[4][4] = {{0, 6, 11, 19}, {0, 7, 13}, {0, 7}, {0}};
        for (unsigned slice = 0; slice < 2; ++slice) {
            const uint32_t timer = 0x640d8 + 4 * slice;
            const uint32_t savedTimer = read(timer);
            write(timer, (savedTimer & ~0xffffffu) | 0xa000u);
            auto phyRead = [&](uint16_t address, uint8_t &value) {
                return xifbC10Byte(address, value, false, fBar, slice);
            };
            auto phyWrite = [&](uint16_t address, uint8_t value) {
                return xifbC10Byte(address, value, true, fBar, slice);
            };
            uint8_t control = 0;
            const bool saved = phyRead(0xc70, control);
            bool ok = saved && phyWrite(0xc70, (control | 4u) & ~1u);
            for (unsigned tx = 0; ok && tx < 2; ++tx) {
                const uint8_t level = levels[2 * slice + tx];
                const unsigned swing = level & 3u, emphasis = (level >> 3) & 3u;
                const uint8_t taps[] = {0, main[swing][emphasis], post[swing][emphasis]};
                for (unsigned index = 0; ok && index < sizeof taps; ++index) {
                    const uint16_t a = static_cast<uint16_t>(0xd80u + (slice ^ tx) * 0x10u + index);
                    uint8_t prev = 0;
                    ok = phyRead(a, prev) && phyWrite(a, (prev & 0xc0u) | taps[index]);
                }
            }
            uint8_t override = 0;
            ok = ok && phyRead(0xd71, override) && phyWrite(0xd71, override | 5u) &&
                phyWrite(0xc70, control | 5u);
            if (saved) ok = phyWrite(0xc70, control & ~1u) && ok;
            write(timer, savedTimer);
            if (!ok) return false;
        }
        return true;
    }
};

// Read-only EDID override loader from /Library/NullMoth/edid-override/<VVVV>-<PPPP>.bin (same trust/validation rules as NVRMFB).
static int xifbReadEdidOverrideFile(const uint8_t *real, uint8_t *out, int cap, char *pathOut, size_t pathCap, int *errOut)
{
    char name[24];
    xifbEdidOverrideName(real, name, sizeof name);
    snprintf(pathOut, pathCap, "/Library/NullMoth/edid-override/%s", name);
    if (errOut) *errOut = 0;
    vfs_context_t ctx = vfs_context_create(NULL);
    vnode_t vp = NULLVP;
    int got = 0;
    int oerr = vnode_open(pathOut, FREAD, 0, 0, &vp, ctx);
    if (errOut) *errOut = oerr;
    if (oerr == 0) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_mode);
        if (vnode_getattr(vp, &va, ctx) != 0)
            XIFBLOG("EDID override %s: no attributes, ignored", pathOut);
        else if (!xifbFileTrusted(va.va_uid, va.va_mode))
            XIFBLOG("EDID override %s: not root-owned or writable by group/others, ignored", pathOut);
        else if (va.va_data_size < 128 || va.va_data_size > (uint64_t)cap)
            XIFBLOG("EDID override %s: %llu B out of range, ignored", pathOut, (unsigned long long)va.va_data_size);
        else {
            uio_t u = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
            if (u) {
                uio_addiov(u, CAST_USER_ADDR_T(out), (user_size_t)va.va_data_size);
                const int rerr = VNOP_READ(vp, u, 0, ctx);
                const uint32_t n = (uint32_t)va.va_data_size;
                if (rerr || uio_resid(u) != 0)
                    XIFBLOG("EDID override %s: read error %d", pathOut, rerr);
                else if (!xifbEdidValid(out, n) || !xifbEdidSameDisplay(out, real))
                    XIFBLOG("EDID override %s: invalid EDID or wrong display, ignored", pathOut);
                else
                    got = (int)n;
                uio_free(u);
            }
        }
        vnode_close(vp, FREAD, ctx);
    }
    vfs_context_rele(ctx);
    return got;
}
static void xifbTimingToIODT(const XifbTiming &m, UInt32 modeId, IODetailedTimingInformationV2 *d)
{
    bzero(d, sizeof *d);
    d->detailedTimingModeID = modeId;
    d->signalConfig = kIODigitalSignal;
    d->pixelClock = d->minPixelClock = d->maxPixelClock = m.pixelClock;
    d->horizontalActive = m.hActive;
    d->horizontalBlanking = m.hBlanking;
    d->horizontalSyncOffset = m.hSyncOffset;
    d->horizontalSyncPulseWidth = m.hSyncPulseWidth;
    d->verticalActive = m.vActive;
    d->verticalBlanking = m.vBlanking;
    d->verticalSyncOffset = m.vSyncOffset;
    d->verticalSyncPulseWidth = m.vSyncPulseWidth;
    d->horizontalSyncConfig = m.hSyncPos ? kIOSyncPositivePolarity : 0;
    d->verticalSyncConfig = m.vSyncPos ? kIOSyncPositivePolarity : 0;
    d->numLinks = 1;
    d->dscCompressedBitsPerPixel = m.dscBppX16;
    d->dscSliceWidth = m.dscSliceWidth;
    d->dscSliceHeight = m.dscSliceHeight;
}
static uint32_t xifbDtRoundedHz(const IODetailedTimingInformationV2 &d)
{
    const uint64_t tot = (uint64_t)(d.horizontalActive + d.horizontalBlanking) * (uint64_t)(d.verticalActive + d.verticalBlanking);
    return tot ? (uint32_t)((d.pixelClock + tot / 2ull) / tot) : 0;
}
static uint32_t xifbDtRefresh16(const IODetailedTimingInformationV2 &d)
{
    const uint64_t tot = (uint64_t)(d.horizontalActive + d.horizontalBlanking) * (uint64_t)(d.verticalActive + d.verticalBlanking);
    return tot ? (uint32_t)(((d.pixelClock << 16) + tot / 2ull) / tot) : 0;
}
// pipe A's frame counter over about half a second: the refresh rate the firmware's mode runs at, in 16.16
static uint32_t xifbMeasureHz(volatile uint32_t *bar)
{
    if (!bar) bar = gRegs;
    const auto frame = [bar] { return bar[0x70040 / 4]; };
    uint32_t a = frame(), b = a;
    for (int i = 0; i < 500 && (b = frame()) == a; i++) IODelay(100);
    if (b == a) return 0;
    uint64_t t0 = mach_absolute_time(); IOSleep(500);
    uint32_t c = frame(); for (int i = 0; i < 300 && frame() == c; i++) IODelay(100);
    uint64_t t1 = mach_absolute_time(), ns; absolutetime_to_nanoseconds(t1 - t0, &ns);
    uint32_t frames = frame() - b;
    return ns ? (uint32_t)(((uint64_t)frames << 16) * 1000000000ull / ns) : 0;
}

// <bootvram> The GOP framebuffer on the ThinkBook lies in stolen memory (phys 0x7a800000), outside both GFX0 BARs, so
// IONDRVFramebuffer on GFX0 finds no VRAM and never comes online: WindowServer's "Creating FB 1 of 1" for the Intel GPU
// fails ("Failed to open connection to framebuffer") and it falls back to UEFIGraphicsFB's .Display_boot, which has no
// GPU above it, so IOPresentment stays off (2026-11-02 21:54). The console range as GFX0 device memory lets the boot
// NDRV find it there. Appended last, so every BAR keeps its index. Boot-arg -xeintelfbnovram skips it.
// true when GFX0 holds the console range afterwards
static bool xifbAddConsoleRange(IOService *pci)
{
    int off = 0;
    if (PE_parse_boot_argn("-xeintelfbnovram", &off, sizeof off)) { XIFBLOG("boot vram: off by boot-arg"); return false; }
    PE_Video v; bzero(&v, sizeof v);
    if (IOService::getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr || !v.v_rowBytes || !v.v_height) {
        XIFBLOG("boot vram: no console info"); return false;
    }
    uint64_t base = v.v_baseAddr, len = v.v_length ? v.v_length : (uint64_t)v.v_rowBytes * v.v_height;
    OSArray *mem = pci->getDeviceMemory(); unsigned n = mem ? mem->getCount() : 0;
    for (unsigned i = 0; i < n; i++) {
        IOMemoryDescriptor *m = OSDynamicCast(IOMemoryDescriptor, mem->getObject(i)); if (!m) continue;
        uint64_t a = m->getPhysicalAddress();
        if (base >= a && base + len <= a + m->getLength()) { XIFBLOG("boot vram: console %#llx already in device memory %u", base, i); return true; }
    }
    IODeviceMemory *c = IODeviceMemory::withRange((IOPhysicalAddress)base, (IOPhysicalLength)len); if (!c) return false;
    OSArray *nm = mem ? OSArray::withArray(mem, n + 1) : OSArray::withCapacity(1);
    bool added = nm && nm->setObject(c);
    if (added) {
        pci->setDeviceMemory(nm);
        XIFBLOG("boot vram: console %lux%lu rowbytes %lu at phys %#llx (%llu B) added as device memory %u", v.v_width,
                v.v_height, v.v_rowBytes, base, len, n);
    }
    OSSafeReleaseNULL(nm); c->release();
    return added;
}


// Hardware cursor on pipe A's cursor plane. Without one IOFramebuffer draws a software cursor, every move damages a
// rect around it, and WindowServer recomposites blurred window backdrops there (the I-119 square).
// The GOP maps a GGTT block for its framebuffer (0xff000000 on the Legion, 0xff600000 on another laptop's firmware, so
// the address is read from PLANE_SURF, not assumed). Our 64 pages at XIFB_CUR_GGTT lie in i915's reserved top of GGTT, so
// pointing them at our own pages leaves everything else alone as long as the GOP block ends below them (curSetup checks).
#define XIFB_CUR_DIM   256u
#define XIFB_CUR_BYTES (XIFB_CUR_DIM * XIFB_CUR_DIM * 4u)
#define XIFB_CUR_SLOTS 2u
#define XIFB_CUR_GGTT  0xfff60000u   /* 2 x 256 KiB (0xfff60000..0xfffe0000), inside i915's reserved top GGTT */
#define XIFB_GSM       0x800000u                     // GGTT PTEs in BAR0
#define XIFB_CUR_CTL   0x70080
#define XIFB_CUR_BASE  0x70084
#define XIFB_CUR_POS   0x70088
#define XIFB_CUR_WM0   0x70140
#define XIFB_CUR_SAGV  0x70158
#define XIFB_CUR_BUF   0x7017c
#define XIFB_P1_BUF    0x7027c
#define XIFB_P1_SURF   0x7019c
// PLANE_CTL_1_A, PLANE_STRIDE_1_A and PLANE_SIZE_1_A (i915 intel_display_regs.h; same offsets as REG_PLANE_*_1A in
// shim/include/xg_fbreloc.h). Used only to find where the firmware framebuffer ends.
#define XIFB_P1_CTL    0x70180
#define XIFB_P1_STRIDE 0x70188
#define XIFB_P1_SIZE   0x70190


// <backlight> Native brightness (2026-11-17) + NVRAM persistence (2026-12-26). The firmware leaves the eDP backlight
// on the south display PWM, controller 0 (BXT_BLC_PWM_CTL 0xc8250 enabled, FREQ 0xc8254, DUTY 0xc8258; Broxton layout
// on display version 14) at 100% on cold boot. Here the framebuffer publishes its register window, restores any saved
// level from /options/nullmoth-backlight immediately, and XeGfxBacklight (below, on PNLF's APP0002) drives DUTY over
// the 0..65535 logical range (mapped to 1..100% of PWM period) with probe sync, startup-max clamping, and debounced
// NVRAM persistence shared with NullMoth. Boot-arg -xeintelfbnobl turns all of it off.
#define XIFB_BL_CTL  0xc8250
#define XIFB_BL_FREQ 0xc8254
#define XIFB_BL_DUTY 0xc8258
static volatile uint32_t *gBlRegs;   // set by the framebuffer once its BAR 0 is mapped
static bool xifbBlOff() { int off = 0; return PE_parse_boot_argn("-xeintelfbnobl", &off, sizeof off); }
static uint32_t xifbBlFreq()         // the PWM period, 0 when the controller is off or not reachable
{
    if (!gBlRegs || !(gBlRegs[XIFB_BL_CTL / 4] & 0x80000000u)) return 0;
    return gBlRegs[XIFB_BL_FREQ / 4];
}
static int32_t xifbBlGet()
{
    const uint32_t f = xifbBlFreq();
    if (!f) return -1;
    return xifbBlLevelFromDuty(f, gBlRegs[XIFB_BL_DUTY / 4]);
}
static bool xifbBlSet(uint32_t v)
{
    const uint32_t f = xifbBlFreq();
    if (!f) return false;
    gBlRegs[XIFB_BL_DUTY / 4] = xifbBlDutyFromLevel(f, v);
    return true;
}
static bool xifbBlNvramRead(uint32_t *level)
{
    if (!level) return false;
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return false;
    OSObject *obj = options->copyProperty(XIFB_BL_NV_VAR);
    OSData *d = OSDynamicCast(OSData, obj);
    uint32_t decoded = 0;
    const bool ok = d && xifbBlDecodeNvram((const uint8_t *)d->getBytesNoCopy(), d->getLength(), decoded);
    if (obj) obj->release();
    options->release();
    if (ok) *level = decoded;
    return ok;
}
static bool xifbBlNvramWrite(uint32_t level)
{
    const uint32_t clamped = xifbBlClampLevel(level);
    uint32_t cur = 0;
    if (xifbBlNvramRead(&cur) && cur == clamped) return true;
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return false;
    uint8_t bytes[3];
    xifbBlEncodeNvram(clamped, bytes);
    OSData *d = OSData::withBytes(bytes, sizeof bytes);
    const bool ok = d && options->setProperty(XIFB_BL_NV_VAR, d);
    if (d) d->release();
    options->release();
    return ok;
}
// </backlight>

static const char kXifbPixelFormats10[] = IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0";

class XeGfxIntelFramebuffer : public IONDRVFramebuffer {
    OSDeclareDefaultStructors(XeGfxIntelFramebuffer)
    uint8_t fRawEdid[XIFB_EDID_MAX] = {}; int fRawEdidLen = 0;
    uint8_t fEdid[XIFB_EDID_MAX] = {}; int fEdidLen = 0;
    uint32_t fHwMeasHz16 = 0, fHwHz16 = 0, fHz16 = 0;
    XifbTiming fEdidModes[XIFB_MAX_EDID_MODES] = {}; int fEdidModeCount = 0;
    uint8_t fDscCaps[16] = {};
    uint8_t fSinkLinkCode = 0;
    uint8_t fSinkLanes = 0;
    bool fSinkVscSdp = false;
    XifbC10Pll fBootC10Pll {};
    XifbC10Pll fActiveC10Pll {};
    XifbMtlScanout fBootScanout {};
    uint32_t fBootDsc[12] = {};
    XifbDscProgram fBootDsc8 {};
    XifbDscProgram fBootDsc10 {};
    bool fHaveBootDsc8 = false, fHaveBootDsc10 = false;
    uint32_t fVrrMinHz = 0, fVrrMaxHz = 0;
    uint32_t fBootW = 0, fBootH = 0;
    IODisplayModeID fBootMode = 100, fCurMode = 100;
    IOIndex fBootDepth = 0, fCurDepth = 0;
    IODetailedTimingInformationV2 fDT[64] = {}; unsigned fNDT = 0;
    bool fModesRequested = false, fModesActive = false, fNoOverride = false;
    bool fRequireHighArm = false, fHighModesetArmed = false;
    bool fTenBitReq = false, fHdrReq = false, fExp30Req = false;
    bool fSupports10Bpc = false, fHdrCapable = false;
    unsigned fHdrMaxLumCode = 0;
    bool fScan30 = false, fHdrActive = false, fHdrMetaSet = false;
    uint8_t fActiveBpc = 8;
    XifbHdrMeta fHdrMeta {};
    bool fTimingRangePublished = false;
    volatile bool fOverrideLoaded = false, fOverrideCheckedReady = false, fControllerReady = false;
    bool fControllerReadyPublished = false;
    thread_call_t fCtrlReadyCall = nullptr;
    void publishControllerReady() {
        if (!__atomic_exchange_n(&fControllerReadyPublished, true, __ATOMIC_ACQ_REL)) {
            setProperty("XeGfxControllerReady", kOSBooleanTrue);
            XIFBLOG("XeGfxControllerReady published");
        }
    }
    bool offersTenBitDesktop() const {
        return fModesActive && fTenBitReq && fSupports10Bpc;
    }
    bool offersHdr10() const {
        return fModesActive && fHdrReq && fHdrCapable && fSupports10Bpc;
    }
    bool experimental30() const {
        return fExp30Req && offersTenBitDesktop() && offersHdr10();
    }
    bool primary10(const IODetailedTimingInformationV2 &d) const {
        return offersHdr10() && (d.detailedTimingModeID & 0xffff0000u) == 0x00050000u &&
               d.dynamicRange == kIODynamicRangeHDR10;
    }
    IOIndex maxDesktopDepth(const IODetailedTimingInformationV2 &) const {
        return (offersTenBitDesktop() || offersHdr10()) ? 1 : 0;
    }
    unsigned addHdr30Modes(unsigned n) {
        if (!offersHdr10()) return n;
        const unsigned cap = (unsigned)(sizeof fDT / sizeof fDT[0]);
        unsigned slot = 0;
        for (int i = 0; i < fEdidModeCount && n < cap; ++i) {
            const XifbTiming &m = fEdidModes[i];
            if (m.requiresDsc && !m.dscBppX16) continue;
            IODetailedTimingInformationV2 hdr;
            xifbTimingToIODT(m, 0x50000u | ((slot++ & 0x7fu) << 8), &hdr);
            hdr.dynamicRange = kIODynamicRangeHDR10;
            hdr.bitsPerColorComponent = kIOBitsPerColorComponent10;
            hdr.colorimetry = kIOColorimetryBT2100;
            hdr.pixelEncoding = kIOPixelEncodingRGB444;
            bool dup = false;
            for (unsigned j = 0; j < n; ++j) {
                if (fDT[j].dynamicRange == kIODynamicRangeHDR10 &&
                    fDT[j].horizontalActive == hdr.horizontalActive &&
                    fDT[j].verticalActive == hdr.verticalActive &&
                    fDT[j].pixelClock == hdr.pixelClock &&
                    fDT[j].horizontalBlanking == hdr.horizontalBlanking &&
                    fDT[j].verticalBlanking == hdr.verticalBlanking) {
                    dup = true; break;
                }
            }
            if (!dup) fDT[n++] = hdr;
        }
        return n;
    }
    void parseColorBootArgs() {
        int fl = 0; uint32_t v = 0;
        if (PE_parse_boot_argn("-xeintelfbno10bit", &fl, sizeof fl)) fTenBitReq = false;
        else if (PE_parse_boot_argn("xeintelfb10bit", &v, sizeof v)) fTenBitReq = v != 0;
        else if (PE_parse_boot_argn("nvfb10bit", &v, sizeof v)) fTenBitReq = v != 0;

        if (PE_parse_boot_argn("-xeintelfbnohdr", &fl, sizeof fl)) fHdrReq = false;
        else if (PE_parse_boot_argn("xeintelfbhdr", &v, sizeof v)) fHdrReq = v != 0;
        else if (PE_parse_boot_argn("nvfbhdr", &v, sizeof v)) fHdrReq = v != 0;

        if (PE_parse_boot_argn("-xeintelfbno30bitexp", &fl, sizeof fl)) fExp30Req = false;
        else if (PE_parse_boot_argn("xeintelfb30bitexp", &v, sizeof v)) fExp30Req = v != 0;
        else if (PE_parse_boot_argn("nvfb30bitexp", &v, sizeof v)) fExp30Req = v != 0;

        if (fTenBitReq || fHdrReq || fExp30Req)
            XIFBLOG("color boot-args: 10bit=%u hdr=%u exp30=%u", (unsigned)fTenBitReq, (unsigned)fHdrReq, (unsigned)fExp30Req);
    }
    void buildGopDscPrograms() {
        fHaveBootDsc8 = false;
        fHaveBootDsc10 = false;
        if (!fBootW || !fBootH || (fBootDsc[1] & 0x80008000u) != 0x80008000u) return;
        const uint16_t bppX16 = static_cast<uint16_t>(fBootDsc[3] & 0xffffu);
        const uint16_t sw = static_cast<uint16_t>((fBootDsc[5] >> 16) & 0xffffu);
        const uint16_t sh = static_cast<uint16_t>(fBootDsc[5] & 0xffffu);
        fHaveBootDsc8 = xifbBuildDscProgramForGeometry(fBootW, fBootH, sw, sh, bppX16, fDscCaps, 8, fBootDsc8);
        fHaveBootDsc10 = xifbBuildDscProgramForGeometry(fBootW, fBootH, sw, sh, bppX16, fDscCaps, 10, fBootDsc10);
        fSupports10Bpc = fHaveBootDsc10 && xifbSinkSupports10Bpc(fDscCaps, fEdid, fEdidLen);
        setProperty("XeGfxSupports10Bpc", fSupports10Bpc);
        if (fTenBitReq && fSupports10Bpc)
            setProperty("XeGfxL10rFlipEnabled", 1ULL, 32);
    }
    IOLock *fEdidLock = nullptr;
    IOMemoryMap *fMmio = nullptr; volatile uint32_t *fR = nullptr;
    IOBufferMemoryDescriptor *fCurMem = nullptr; IOMemoryMap *fCurMap = nullptr; uint32_t *fCurKva = nullptr;
    uint64_t fCurPte[XIFB_CUR_SLOTS * XIFB_CUR_BYTES / 4096] = {};
    unsigned fCurSlot = 0;
    IOSimpleLock *fCurLock = nullptr; bool fCurReady = false, fCurDdb = false, fCurOn = false;
    int dtIndex(IODisplayModeID id) const {
        for (unsigned i = 0; i < fNDT; i++)
            if ((IODisplayModeID)fDT[i].detailedTimingModeID == id) return (int)i;
        return -1;
    }
    bool dtIsBootRate(const IODetailedTimingInformationV2 &d) const {
        if (fBootW && fBootH && (d.horizontalActive != fBootW || d.verticalActive != fBootH)) return false;
        const uint32_t hwHz = fHwHz16 ? ((fHwHz16 + 0x8000u) >> 16) : 60u;
        const uint32_t dHz = xifbDtRoundedHz(d);
        return dHz + 1u >= hwHz && dHz <= hwHz + 1u;
    }
    unsigned seedEdidDT(unsigned n) {
        const unsigned cap = (unsigned)(sizeof fDT / sizeof fDT[0]);
        for (int i = 0; i < fEdidModeCount && n < cap; i++) {
            const XifbTiming &m = fEdidModes[i];
            if (m.requiresDsc && !m.dscBppX16) continue;
            const uint32_t hz = (m.refreshMHz + 500u) / 1000u;
            bool have = false;
            for (unsigned j = 0; j < n; j++) {
                if (fDT[j].horizontalActive != m.hActive || fDT[j].verticalActive != m.vActive) continue;
                if (fDT[j].horizontalScaled || fDT[j].verticalScaled) continue;
                const uint32_t dhz = xifbDtRoundedHz(fDT[j]);
                if (dhz + 1u >= hz && dhz <= hz + 1u) { have = true; break; }
            }
            if (have) continue;
            IODetailedTimingInformationV2 timing;
            xifbTimingToIODT(m, 0x10000u | ((UInt32)i << 8), &timing);
            if (!dtIsBootRate(timing)) fDT[n++] = timing;
        }
        return n;
    }
    void publishTimingRange() {
        IODisplayTimingRangeV1 r; bzero(&r, sizeof r);
        r.minPixelClock = 25000000ull; r.maxPixelClock = 2700000000ull; r.maxPixelError = 0;
        r.supportedSyncFlags = kIORangeSupportsSeparateSyncs;
        r.supportedSignalLevels = 0; r.supportedSignalConfigs = kIODigitalSignal;
        r.minFrameRate = 23; r.maxFrameRate = 1000;
        r.minLineRate = 10000; r.maxLineRate = 1000000;
        r.maxHorizontalTotal = 16384; r.maxVerticalTotal = 16384;
        r.charSizeHorizontalActive = r.charSizeHorizontalBlanking = r.charSizeHorizontalSyncOffset = r.charSizeHorizontalSyncPulse = 1;
        r.charSizeVerticalActive = r.charSizeVerticalBlanking = r.charSizeVerticalSyncOffset = r.charSizeVerticalSyncPulse = 1;
        r.charSizeHorizontalBorderLeft = r.charSizeHorizontalBorderRight = r.charSizeVerticalBorderTop = r.charSizeVerticalBorderBottom = 1;
        r.charSizeHorizontalTotal = r.charSizeVerticalTotal = 1;
        r.minHorizontalActiveClocks = 320; r.maxHorizontalActiveClocks = 8192;
        r.minHorizontalBlankingClocks = 0; r.maxHorizontalBlankingClocks = 8192;
        r.minHorizontalSyncOffsetClocks = 0; r.maxHorizontalSyncOffsetClocks = 8192;
        r.minHorizontalPulseWidthClocks = 1; r.maxHorizontalPulseWidthClocks = 8192;
        r.minVerticalActiveClocks = 200; r.maxVerticalActiveClocks = 8192;
        r.minVerticalBlankingClocks = 0; r.maxVerticalBlankingClocks = 8192;
        r.minVerticalSyncOffsetClocks = 0; r.maxVerticalSyncOffsetClocks = 8192;
        r.minVerticalPulseWidthClocks = 1; r.maxVerticalPulseWidthClocks = 8192;
        r.maxNumLinks = 1; r.minLink0PixelClock = 25000; r.maxLink0PixelClock = 1200000;
        r.supportedPixelEncoding = kIORangePixelEncodingRGB444;
        r.supportedBitsPerColorComponent = kIORangeBitsPerColorComponent8 |
            ((fTenBitReq && fSupports10Bpc) || (fHdrReq && fHdrCapable && fSupports10Bpc)
                 ? kIORangeBitsPerColorComponent10 : 0);
        r.supportedColorimetryModes = kIORangeColorimetryNativeRGB | kIORangeColorimetrysRGB;
        r.supportedDynamicRangeModes = kIORangeDynamicRangeSDR;
        if (fHdrReq && fHdrCapable && fSupports10Bpc) {
            r.supportedColorimetryModes |= kIORangeColorimetryBT2020 | kIORangeColorimetryBT2100;
            r.supportedDynamicRangeModes |= kIORangeDynamicRangeHDR10;
        }
        if (OSData *g = OSData::withBytes(&r, sizeof r)) { setProperty(kIOFBTimingRangeKey, g); g->release(); }
        fTimingRangePublished = true;
    }
    void rebuildEdidModes(const char *src) {
        if (fEdidLen < 128) return;
        fEdidModeCount = xifbParseEdidTimings(fEdid, fEdidLen, fBootW, fBootH, fEdidModes, XIFB_MAX_EDID_MODES);
        if (!fEdidModeCount && fBootW && fBootH)
            fEdidModeCount = xifbParseEdidTimings(fEdid, fEdidLen, 0, 0, fEdidModes, XIFB_MAX_EDID_MODES);
        for (int i = 0; i < fEdidModeCount; ++i) {
            auto &mode = fEdidModes[i];
            if (!xifbPlanEdpDsc(mode, fDscCaps)) continue;
            // Use the GOP slice height when the running source has the same picture
            // split and compression profile. Keep the original GOP PPS separate.
            xifbMtlReuseGopDscHeight(mode, fBootDsc);
            const uint32_t symbolClock = fSinkLinkCode == 0x1e && xifbC10DpClockKHz(fBootC10Pll)
                ? xifbC10DpClockKHz(xifbC10Hbr3()) : 0;
            XifbMtlMode program;
            if (!xifbBuildMtlMode(mode, fDscCaps, symbolClock, fSinkLanes, program)) {
                mode.dscBppX16 = mode.dscSliceWidth = mode.dscSliceHeight = 0;
                continue;
            }
            const unsigned hz = (mode.refreshMHz + 500u) / 1000u;
            if (OSData *pps = OSData::withBytes(program.dsc.sinkPps, sizeof program.dsc.sinkPps)) {
                char key[32];
                snprintf(key, sizeof key, "XeGfxDscPps%uHz", hz);
                setProperty(key, pps);
                pps->release();
            }
            XIFBLOG("Display14 %u Hz with %u kHz symbol clock: %u DSC engines, data M/N %#x/%#x, link M/N %#x/%#x",
                    hz, program.symbolClockKHz, (unsigned)program.dsc.engineCount,
                    program.dataM, program.dataN, program.linkM, program.linkN);
        }
        fVrrMinHz = 0; fVrrMaxHz = 0;
        xifbEdidVerticalRange(fEdid, fEdidLen, &fVrrMinHz, &fVrrMaxHz);
        fHdrMaxLumCode = 0;
        fHdrCapable = xifbEdidHdrPq(fEdid, fEdidLen, &fHdrMaxLumCode);
        buildGopDscPrograms();
        setProperty("XeGfxHdrCapable", fHdrCapable);
        if (fTimingRangePublished) publishTimingRange();
        if (!fOverrideLoaded) {
            fHwHz16 = fHwMeasHz16 ? xifbSnapHzModes(fEdidModes, fEdidModeCount, fHwMeasHz16)
                                 : (fEdidModeCount > 0 ? fEdidModes[0].refresh16 : 0);
        }
        if (fCurMode == fBootMode) fHz16 = fHwHz16;
        setProperty("XeGfxEdidSource", src);
        setProperty("XeGfxAuxEdidBytes", static_cast<uint64_t>(fEdidLen), 32);
        setProperty("XeGfxEdidModeCount", static_cast<uint64_t>(fEdidModeCount), 32);
        setProperty("XeGfxMeasuredRefresh16", static_cast<uint64_t>(fHwHz16), 32);
        char summary[256] = "";
        int pos = 0;
        for (int i = 0; i < fEdidModeCount && pos < (int)sizeof(summary) - 24; i++) {
            const XifbTiming &m = fEdidModes[i];
            pos += snprintf(summary + pos, sizeof(summary) - (size_t)pos, "%s%ux%u@%u.%02uHz%s",
                            i ? " " : "", m.hActive, m.vActive, m.refreshMHz / 1000u, (m.refreshMHz % 1000u) / 10u,
                            m.requiresDsc ? "(DSC)" : "");
        }
        setProperty("XeGfxEdidModes", summary);
        if (fVrrMinHz && fVrrMaxHz) {
            char vrr[32];
            snprintf(vrr, sizeof vrr, "%u-%u Hz", fVrrMinHz, fVrrMaxHz);
            setProperty("XeGfxEdidVrrRange", vrr);
        }
        XIFBLOG("EDID modes (%s, %d B, %d mode(s)): %s", src, fEdidLen, fEdidModeCount, summary[0] ? summary : "none");
    }
    bool ensureEdidOverride() {
        if (fNoOverride || fRawEdidLen < 128 || fOverrideLoaded || fOverrideCheckedReady) return false;
        if (!fEdidLock) return false;
        IOLockLock(fEdidLock);
        bool loaded = false;
        if (!fOverrideLoaded && !fOverrideCheckedReady) {
            uint8_t ov[XIFB_EDID_MAX];
            char path[96] = "";
            int oerr = 0;
            int got = xifbReadEdidOverrideFile(fRawEdid, ov, XIFB_EDID_MAX, path, sizeof path, &oerr);
            if (got >= 128) {
                bcopy(ov, fEdid, (size_t)got);
                fEdidLen = got;
                fOverrideLoaded = true;
                rebuildEdidModes("override");
                XIFBLOG("EDID override active: %s (%d B)", path, got);
                loaded = true;
            } else if (fControllerReady) {
                fOverrideCheckedReady = true;
                XIFBLOG("EDID override %s: not present/used (open err %d), keeping AUX EDID", path, oerr);
            }
        }
        IOLockUnlock(fEdidLock);
        return loaded;
    }
    void captureDisplay14Info() {
        if (!gRegs) return;
        char rbuf[384];
        snprintf(rbuf, sizeof rbuf,
                 "gmd=%08x dssm=%08x de_pll=%08x cdclk=%08x squash=%08x "
                 "htot=%08x hblk=%08x hsync=%08x vtot=%08x vblk=%08x vsync=%08x src=%08x "
                 "dm1=%08x dn1=%08x lm1=%08x ln1=%08x func=%08x msa=%08x tp=%08x tc=%08x pm=%08x "
                 "ddi=%08x b1=%08x b2=%08x b3=%08x valf=%08x clk=%08x",
                 xr(0x510a0), xr(0x51004), xr(0x46070), xr(0x46000), xr(0x46008),
                 xr(0x60000), xr(0x60004), xr(0x60008), xr(0x6000c), xr(0x60010), xr(0x60014), xr(0x6001c),
                 xr(0x60030), xr(0x60034), xr(0x60040), xr(0x60044), xr(0x60400), xr(0x60410), xr(0x60540), xr(0x70008), xr(0x70030),
                 xr(0x64000), xr(0x64004), xr(0x64008), xr(0x6400c), xr(0x64030), xr(0x640e0));
        setProperty("XeGfxDisplay14Regs", rbuf);
        XIFBLOG("Display14 GOP: %s", rbuf);
        // Meteor Lake Pipe A VDSC. The two engines are 0x100 bytes apart.
        if (xr(0x510a0) == 0x03800008u && (xr(0x60540) & (1u << 31))) {
            constexpr uint32_t dss1 = 0x78000, dss2 = 0x78004;
            constexpr uint32_t pps0 = 0x78070, pps1 = 0x78170;
            const uint32_t dsc[] = { xr(dss1), xr(dss2), xr(pps0), xr(pps0 + 4), xr(pps0 + 8), xr(pps0 + 12), xr(pps0 + 64),
                                     xr(pps1), xr(pps1 + 4), xr(pps1 + 8), xr(pps1 + 12), xr(pps1 + 64) };
            bcopy(dsc, fBootDsc, sizeof dsc);
            if (OSData *data = OSData::withBytes(dsc, sizeof dsc)) {
                setProperty("XeGfxDisplay14GopDsc", data);
                data->release();
            }
            if (const char *error = xifbC10ReadPll(fBootC10Pll)) {
                fBootC10Pll = {};
                setProperty("XeGfxDisplay14C10Read", error);
            } else if (OSData *data = OSData::withBytes(&fBootC10Pll, sizeof fBootC10Pll)) {
                XifbMtlPort port(gRegs);
                fBootScanout = xifbMtlReadScanout(port, fBootC10Pll);
                fActiveC10Pll = fBootC10Pll;
                setProperty("XeGfxDisplay14C10Pll", data);
                setProperty("XeGfxDisplay14C10ClockKHz", static_cast<uint64_t>(xifbC10DpClockKHz(fBootC10Pll)), 32);
                data->release();
            }
        }
        uint8_t d100[16] = {}, d110[8] = {}, d200[8] = {}, rates[16] = {};
        bool ok1 = xifbDpcdRead(0x100, d100, 16);
        if (ok1 && (d100[0] == 0x06 || d100[0] == 0x0a || d100[0] == 0x14 || d100[0] == 0x1e)) {
            fSinkLinkCode = d100[0];
            fSinkLanes = d100[1] & 0x1fu;
        }
        bool ok2 = xifbDpcdRead(0x110, d110, 8);
        bool ok3 = xifbDpcdRead(0x200, d200, 8);
        bool okr = xifbDpcdRead(0x010, rates, 16);
        char dbuf[256];
        snprintf(dbuf, sizeof dbuf,
                 "100(%d):%02x%02x%02x%02x%02x%02x%02x%02x-%02x%02x%02x 115(%d):%02x 202(%d):%02x%02x%02x "
                 "lt=%08x dip=%08x tclk=%08x r0=%04x r7=%04x",
                 ok1 ? 1 : 0, d100[0], d100[1], d100[2], d100[3], d100[4], d100[5], d100[6], d100[7], d100[8], d100[9], d100[10],
                 ok2 ? 1 : 0, d110[5], ok3 ? 1 : 0, d200[2], d200[3], d200[4],
                 xr(0x45270), xr(0x60200), xr(0x46140),
                 okr ? (unsigned)(rates[0] | (rates[1] << 8)) : 0u,
                 okr ? (unsigned)(rates[14] | (rates[15] << 8)) : 0u);
        setProperty("XeGfxDpcdLink", dbuf);
        XIFBLOG("Display14 DPCD: %s", dbuf);
    }
    void captureSinkCompressionState() {
        // DP 1.4 DPCD: receiver DSC capabilities, FEC capability/configuration and sink DSC enable.
        if (!xifbDpcdRead(0x060, fDscCaps, sizeof fDscCaps)) {
            XIFBLOG("DPCD DSC capabilities unavailable");
            return;
        }
        if (OSData *caps = OSData::withBytes(fDscCaps, sizeof fDscCaps)) {
            setProperty("XeGfxDpcdDscCaps", caps);
            caps->release();
        }
        if (!(fDscCaps[0] & 1u)) return;

        uint8_t state = 0;
        if (xifbDpcdRead(0x160, &state, 1))
            setProperty("XeGfxDpcdDscEnable", static_cast<uint64_t>(state), 32);
        if (xifbDpcdRead(0x090, &state, 1)) {
            setProperty("XeGfxDpcdFecCaps", static_cast<uint64_t>(state), 32);
            if ((state & 1u) && xifbDpcdRead(0x120, &state, 1))
                setProperty("XeGfxDpcdFecConfig", static_cast<uint64_t>(state), 32);
        }
        uint8_t rxFeat = 0;
        fSinkVscSdp = xifbDpcdRead(0x2210, &rxFeat, 1) && ((rxFeat & 0x08u) != 0);
        setProperty("XeGfxDpcdVscSdp", fSinkVscSdp);
    }
    static void curFlush(const void *p, size_t n) {
        for (uintptr_t a = (uintptr_t)p & ~63ul, e = (uintptr_t)p + n; a < e; a += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(a) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
    }
    uint32_t rd(uint32_t o) { return fR[o / 4]; }
    void wr(uint32_t o, uint32_t v) { fR[o / 4] = v; }
    void waitFrame() { uint32_t a = rd(0x70040); for (int i = 0; i < 50 && rd(0x70040) == a; i++) IODelay(500); }
    // our PTEs, rewritten when anything else changed them; PAT index 2 (uncached) like i915 gives scanout on MTL
    void curPtes() {
        volatile uint64_t *g = (volatile uint64_t *)((volatile uint8_t *)fR + XIFB_GSM) + (XIFB_CUR_GGTT >> 12);
        bool chg = false;
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) if (g[i] != fCurPte[i]) { g[i] = fCurPte[i]; chg = true; }
        if (chg) { wr(0x101008, 1); (void)rd(0x101008); }
    }
    bool curSetup() {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfbnohwc", &off, sizeof off) || !fR) return false;
        // Accept the GOP's framebuffer wherever the firmware put it, as long as it ends below our cursor pages. The block
        // is PLANE_SURF (page aligned base) for PLANE_STRIDE (64 byte units, linear) times PLANE_SIZE height (field is
        // height - 1, bits 31:16) bytes, the same arithmetic as fbr_target_scanned() in xg_fbreloc.h. A tiled plane has
        // another stride unit, so it is refused rather than guessed at. The idea of not pinning the address comes from a
        // public fork's 0.9.5 (a laptop whose GOP sits at 0xff600000); this check is our own.
        // PLANE_BUF_CFG stays pinned (start 0, end 0x7ff: all 2048 DBUF blocks): curDdb() carves the cursor's 32 blocks
        // out of exactly that allocation and writes plane 1 back as 0x07df0000. A different split would be overwritten
        // blindly. That depends on the display engine's DBUF, not on a GGTT address, so it is not machine specific here.
        const uint32_t surf = rd(XIFB_P1_SURF), pctl = rd(XIFB_P1_CTL);
        const uint64_t fbBytes = ((uint64_t)(rd(XIFB_P1_STRIDE) & 0x7ffu) * 64u) * (((rd(XIFB_P1_SIZE) >> 16) & 0xffffu) + 1u);
        const uint64_t fbEnd = (uint64_t)surf + ((fbBytes + 0xfffu) & ~0xfffull);
        const bool tiled = (pctl & (7u << 10)) != 0;                       // PLANE_CTL_TILED bits 12:10, 0 is linear
        const bool overlap = !fbBytes || fbEnd > XIFB_CUR_GGTT;      // the block must end at or below our 64 pages (also refuses one above)
        if (rd(XIFB_CUR_CTL) || !surf || (surf & 0xfffu) || tiled || overlap || rd(XIFB_P1_BUF) != 0x07ff0000u) {
            XIFBLOG("hw cursor off: display not as the GOP left it (cur %08x surf %08x end %llx buf %08x ctl %08x)", rd(XIFB_CUR_CTL),
                    surf, (unsigned long long)fbEnd, rd(XIFB_P1_BUF), pctl);
            return false;
        }
        const size_t bytes = XIFB_CUR_SLOTS * XIFB_CUR_BYTES;
        fCurMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes, 0x7ffffff000ull);
        if (!fCurMem || fCurMem->prepare() != kIOReturnSuccess) { XIFBLOG("hw cursor off: no memory"); return false; }
        fCurMap = fCurMem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!fCurMap) { XIFBLOG("hw cursor off: no mapping"); return false; }
        fCurKva = (uint32_t *)fCurMap->getVirtualAddress();
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) {
            IOByteCount len = 0; addr64_t pa = fCurMem->getPhysicalSegment((IOByteCount)i * 4096, &len, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfff)) { XIFBLOG("hw cursor off: page %u at %llx", i, (unsigned long long)pa); return false; }
            fCurPte[i] = pa | 1 | (1ull << 53);
        }
        bzero(fCurKva, bytes); curFlush(fCurKva, bytes);
        fCurLock = IOSimpleLockAlloc();
        fCurReady = fCurLock != nullptr;
        XIFBLOG("hw cursor ready: %ux%u ARGB at GGTT %08x, firmware framebuffer %08x-%llx", XIFB_CUR_DIM, XIFB_CUR_DIM,
                XIFB_CUR_GGTT, surf, (unsigned long long)fbEnd);
        return fCurReady;
    }
    // the GOP gave plane 1 all 2048 DBUF blocks; the cursor takes the last 32 (i915's single-pipe cursor share)
    void curDdb() {
        if (fCurDdb) return;
        wr(XIFB_P1_BUF, 0x07df0000u); wr(XIFB_P1_SURF, rd(XIFB_P1_SURF)); waitFrame(); waitFrame();
        wr(XIFB_CUR_BUF, 0x07ff07e0u);
        wr(XIFB_CUR_WM0, (1u << 31) | (3u << 14) | 8u);
        wr(XIFB_CUR_SAGV, (1u << 31) | (6u << 14) | 16u);
        fCurDdb = true;
    }
    void curRegs(SInt32 x, SInt32 y, bool on) {
        uint32_t pos = (x < 0 ? (1u << 15) | (uint32_t)(-x & 0xfff) : (uint32_t)(x & 0xfff)) |
                       (y < 0 ? (1u << 31) | ((uint32_t)(-y & 0xfff) << 16) : ((uint32_t)(y & 0xfff) << 16));
        wr(XIFB_CUR_POS, pos);
        wr(XIFB_CUR_CTL, on ? (1u << 14) | 0x23u : 0);  // trickle feed off, 256x256 ARGB (0x27 is 64x64)
        wr(XIFB_CUR_BASE, XIFB_CUR_GGTT + fCurSlot * XIFB_CUR_BYTES);   // arms CTL, POS, WM and BUF_CFG
    }
    SInt32 fCurX = 0, fCurY = 0; bool fCurVis = false, fCurImg = false;
public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override {
        IOReturn result = IONDRVFramebuffer::newUserClient(task, security, type, client);
        setProperty("XeGfxLastClientType", (unsigned long long)type, 32);
        setProperty("XeGfxLastClientResult", (unsigned long long)(uint32_t)result, 32);
        XIFBLOG("newUserClient type %u result %#x", (unsigned)type, (unsigned)result);
        // Publish XeGfxControllerReady after IOFramebuffer::open() and the
        // first framebuffer client attach so Display14 can accept high modes.
        if (result == kIOReturnSuccess && type == 0 && fControllerReady)
            publishControllerReady();
        return result;
    }
    IOReturn enableController() override {
        IOReturn result = IONDRVFramebuffer::enableController();
        setProperty("XeGfxEnableResult", (unsigned long long)(uint32_t)result, 32);
        if (result == kIOReturnSuccess) {
            fControllerReady = true;
            ensureEdidOverride();
            const bool knownPanel = fRawEdidLen >= 128 && fRawEdid[8] == 0x30 && fRawEdid[9] == 0xae &&
                                   fRawEdid[10] == 0xa1 && fRawEdid[11] == 0x8b;
            const bool usableLink = fSinkLinkCode == 0x1e && fSinkLanes == 4 &&
                                    xifbC10DpClockKHz(fBootC10Pll) == 162000 &&
                                    (fBootDsc[1] & 0x80008000u) == 0x80008000u;
            if (fModesRequested && knownPanel && usableLink && fEdidModeCount > 1 && !fModesActive) {
                IODisplayModeID mode = 0;
                IOIndex depth = 0;
                const IOReturn modeResult = IONDRVFramebuffer::getCurrentDisplayMode(&mode, &depth);
                if (modeResult == kIOReturnSuccess && mode != 0) {
                    fCurMode = fBootMode = mode;
                    fCurDepth = fBootDepth = depth;
                    fModesActive = true;
                    fNDT = addHdr30Modes(seedEdidDT(0));
                    publishTimingRange();
                }
                XIFBLOG("experimental modes %s: native mode %#x, depth %u, 10bit=%u hdr=%u, result %#x",
                        fModesActive ? "enabled" : "disabled", (unsigned)mode, (unsigned)depth,
                        (unsigned)offersTenBitDesktop(), (unsigned)offersHdr10(), (unsigned)modeResult);
            }
            // Defer high-mode readiness until newUserClient(0), with a 500 ms fallback.
            if (!fCtrlReadyCall) {
                fCtrlReadyCall = thread_call_allocate(
                    [](thread_call_param_t p0, thread_call_param_t) {
                        auto *self = static_cast<XeGfxIntelFramebuffer *>(p0);
                        self->publishControllerReady();
                        self->release();
                    }, this);
            }
            if (fCtrlReadyCall && !__atomic_load_n(&fControllerReadyPublished, __ATOMIC_ACQUIRE)) {
                retain();
                uint64_t dl;
                clock_interval_to_deadline(500, kMillisecondScale, &dl);
                if (thread_call_enter_delayed(fCtrlReadyCall, dl)) release();
            }
        }
        XIFBLOG("enableController result %#x", (unsigned)result);
        return result;
    }
    IOReturn doDriverIO(UInt32 commandID, void *contents, UInt32 commandCode, UInt32 commandKind) override {
        IOReturn result = IONDRVFramebuffer::doDriverIO(commandID, contents, commandCode, commandKind);
        if (result) {
            setProperty("XeGfxLastDriverCommand", (unsigned long long)commandCode, 32);
            setProperty("XeGfxLastDriverResult", (unsigned long long)(uint32_t)result, 32);
            XIFBLOG("doDriverIO command %u kind %u result %#x", (unsigned)commandCode, (unsigned)commandKind, (unsigned)result);
        }
        return result;
    }
    IOReturn getAttribute(IOSelect attr, uintptr_t *value) override {
        if (attr == kIOHardwareCursorAttribute) { if (value) *value = fCurReady; return kIOReturnSuccess; }
        return IONDRVFramebuffer::getAttribute(attr, value);
    }
    IOReturn setAttribute(IOSelect attr, uintptr_t value) override {
        if (attr == kIOFBHDRMetaDataAttribute) {
            if (!offersHdr10() || value <= 0x1000) return value <= 0x1000 ? kIOReturnBadArgument : kIOReturnUnsupported;
            const IOFBHDRMetaDataV1 &v = ((const IOFBHDRMetaData *)value)->v1;
            fHdrMeta.primaryX[0] = v.displayPrimary_X0; fHdrMeta.primaryY[0] = v.displayPrimary_Y0;
            fHdrMeta.primaryX[1] = v.displayPrimary_X1; fHdrMeta.primaryY[1] = v.displayPrimary_Y1;
            fHdrMeta.primaryX[2] = v.displayPrimary_X2; fHdrMeta.primaryY[2] = v.displayPrimary_Y2;
            fHdrMeta.whiteX = v.displayPrimary_X;       fHdrMeta.whiteY = v.displayPrimary_Y;
            fHdrMeta.maxLum = v.desiredLuminance_Max;   fHdrMeta.minLum = v.desiredLuminance_Min;
            fHdrMeta.maxCll = v.desiredLightLevel_Max;  fHdrMeta.maxFall = v.desiredLightLevel_Avg;
            fHdrMetaSet = true;
            XIFBLOG("HDR metadata: maxLum %u, minLum %u, CLL %u, FALL %u",
                    (unsigned)fHdrMeta.maxLum, (unsigned)fHdrMeta.minLum,
                    (unsigned)fHdrMeta.maxCll, (unsigned)fHdrMeta.maxFall);
            if (fHdrActive && fR) {
                XifbMtlPort port(fR);
                xifbMtlWriteHdrSdp(port, true, fHdrMeta, fActiveBpc, fSinkVscSdp);
            }
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::setAttribute(attr, value);
    }
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override {
        if (functionName && functionName->isEqualTo("xeScanoutFlags")) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<uint32_t *>(param1) = __atomic_load_n(&fScan30, __ATOMIC_ACQUIRE) ? 0x1u : 0u;
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    }
    const char *getPixelFormats() override {
        return (offersTenBitDesktop() || offersHdr10()) ? kXifbPixelFormats10 : IONDRVFramebuffer::getPixelFormats();
    }
    IOReturn setCursorImage(void *img) override {
        if (!fCurReady) return IONDRVFramebuffer::setCursorImage(img);
        const size_t bytes = XIFB_CUR_DIM * XIFB_CUR_DIM * 4;
        uint32_t *st = (uint32_t *)IOMalloc(bytes); if (!st) return kIOReturnNoMemory;
        bzero(st, bytes);
        IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
        d.majorVersion = kHardwareCursorDescriptorMajorVersion; d.minorVersion = kHardwareCursorDescriptorMinorVersion;
        d.width = XIFB_CUR_DIM; d.height = XIFB_CUR_DIM; d.bitDepth = 32; d.supportedSpecialEncodings = kTransparentEncodedPixel;
        IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
        ci.majorVersion = kHardwareCursorInfoMajorVersion; ci.minorVersion = kHardwareCursorInfoMinorVersion;
        ci.hardwareCursorData = (UInt8 *)st;
        bool ok = convertCursorImage(img, &d, &ci) && ci.cursorWidth && ci.cursorHeight &&
                  ci.cursorWidth <= XIFB_CUR_DIM && ci.cursorHeight <= XIFB_CUR_DIM;
        const unsigned nextSlot = fCurSlot ^ 1u;
        uint32_t *dst = fCurKva + nextSlot * (XIFB_CUR_DIM * XIFB_CUR_DIM);
        if (ok) {
            // premultiplied ARGB into the inactive slot, then flush WB cache lines to DRAM before arming CUR_BASE
            for (unsigned y = 0; y < XIFB_CUR_DIM; y++)
                for (unsigned x = 0; x < XIFB_CUR_DIM; x++) {
                    uint32_t p = (y < ci.cursorHeight && x < ci.cursorWidth) ? st[y * ci.cursorWidth + x] : 0, a = p >> 24;
                    uint32_t r = (((p >> 16) & 255) * a + 127) / 255, g = (((p >> 8) & 255) * a + 127) / 255, b = ((p & 255) * a + 127) / 255;
                    dst[y * XIFB_CUR_DIM + x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            curFlush(dst, bytes);
        }
        IOFree(st, bytes);
        static unsigned n; if (++n <= 4) XIFBLOG("hw cursor image %u: %s %ux%u", n, ok ? "ok" : "declined", (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight);
        if (!ok) return kIOReturnUnsupported;
        curDdb();   // once: waits two frames, so here (thread context) and not in setCursorState
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        fCurSlot = nextSlot;
        curPtes(); fCurImg = true; if (fCurDdb) curRegs(fCurX, fCurY, fCurVis);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        return kIOReturnSuccess;
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (!fCurReady) return IONDRVFramebuffer::setCursorState(x, y, visible);
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        fCurX = x; fCurY = y; fCurVis = visible;
        if (fCurDdb) curRegs(x, y, visible && fCurImg);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        static unsigned n; if (++n <= 3) XIFBLOG("hw cursor state %u: %d,%d %s", n, (int)x, (int)y, visible ? "shown" : "hidden");
        return kIOReturnSuccess;
    }
    IOService *probe(IOService *provider, SInt32 *score) override {
        if (!xegfx_fb_boot_enabled()) return nullptr;
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfboff", &off, sizeof off)) { XIFBLOG("off by boot-arg"); return nullptr; }
        if (xifbGuardEnabled() && xifbGuardTripped()) { XIFBLOG("boot guard tripped (two starts before the 120 s clear): declining"); return nullptr; }
        return IONDRVFramebuffer::probe(provider, score);
    }
    bool start(IOService *provider) override {
        if (xifbGuardEnabled()) {
            xifbGuardCount();
            // IOGraphics owns the WindowServer-active attribute, so clear after 120 s of uptime.
            static thread_call_t tc;
            if (!tc) tc = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { xifbGuardClear(); }, nullptr);
            if (tc) { uint64_t dl; clock_interval_to_deadline(120, kSecondScale, &dl); thread_call_enter_delayed(tc, dl); }
        }
        // System Profiler names the GPU from the PCI device's "model"; without it About This Mac shows a bare "Display"
        if (!provider->getProperty("model")) {
            IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
            const char *model = xifbModelName(pci ? pci->configRead16(kIOPCIConfigDeviceID) : 0);
            if (OSData *m = OSData::withBytes(model, (unsigned)strlen(model) + 1)) { provider->setProperty("model", m); m->release(); }
        }
        // System Profiler shows VRAM,totalMB of an Intel PCI device as "VRAM (Dynamic, Max)", else the 15 MB GOP
        // framebuffer. Same size ANV gives its heap: 3/4 of RAM above 4 GB, half below. xeintelfbvram=<MB> overrides.
        if (!provider->getProperty("VRAM,totalMB")) {
            uint32_t mb = 0;
            if (!PE_parse_boot_argn("xeintelfbvram", &mb, sizeof mb)) {
                uint64_t ram = 0; size_t len = sizeof ram;
                if (!sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) && ram)
                    mb = (uint32_t)((ram <= (4ull << 30) ? ram / 2 : ram / 4 * 3) >> 20);
            }
            if (mb) { provider->setProperty("VRAM,totalMB", (unsigned long long)mb, 32); XIFBLOG("VRAM,totalMB %u", mb); }
        }
        {
            int fl = 0;
            // The ThinkBook's measured C10 and DSC configuration is checked after
            // the AUX read. Keep the GOP-only path available for escape boots.
            fModesRequested = !xegfx_boot_disabled() &&
                              !PE_parse_boot_argn("-xeintelfbsinglemode", &fl, sizeof fl);
            fRequireHighArm = PE_parse_boot_argn("-xeintelfbarmhigh", &fl, sizeof fl) != 0;
            fNoOverride = PE_parse_boot_argn("-xeintelfbnoedidoverride", &fl, sizeof fl) != 0;
            parseColorBootArgs();
            fEdidLock = IOLockAlloc();
            PE_Video pv; bzero(&pv, sizeof pv);
            if (IOService::getPlatform()->getConsoleInfo(&pv) == kIOReturnSuccess && pv.v_width && pv.v_height) {
                fBootW = (uint32_t)pv.v_width;
                fBootH = (uint32_t)pv.v_height;
            }
        }
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            int off = 0;
            if (!PE_parse_boot_argn("-xeintelfbnoedid", &off, sizeof off))
                if (IOMemoryMap *m = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
                    gRegs = (volatile uint32_t *)m->getVirtualAddress();
                    if ((!fBootW || !fBootH)) {
                        const uint32_t psz = xr(XIFB_P1_SIZE);
                        if (psz) { fBootW = (psz & 0xffffu) + 1u; fBootH = ((psz >> 16) & 0xffffu) + 1u; }
                    }
                    captureDisplay14Info();
                    if (xifbReadEdid(fRawEdid, &fRawEdidLen)) {
                        bcopy(fRawEdid, fEdid, (size_t)fRawEdidLen);
                        fEdidLen = fRawEdidLen;
                        XIFBLOG("EDID %d B, maker %02x%02x product %02x%02x, %ux%u mm", fEdidLen, fEdid[8], fEdid[9], fEdid[11],
                                fEdid[10], fEdid[21] * 10, fEdid[22] * 10);
                    } else { fRawEdidLen = 0; fEdidLen = 0; XIFBLOG("EDID: AUX A read failed, the display stays unnamed"); }
                    captureSinkCompressionState();
                    fHwMeasHz16 = xifbMeasureHz();
                    if (fEdidLen >= 128) rebuildEdidModes("aux");
                    else fHwHz16 = fHz16 = fHwMeasHz16;
                    XIFBLOG("refresh measured %u.%02u Hz, reported %u.%02u Hz", fHwMeasHz16 >> 16, ((fHwMeasHz16 & 0xffff) * 100) >> 16,
                            fHwHz16 >> 16, ((fHwHz16 & 0xffff) * 100) >> 16);
                    gRegs = nullptr; fMmio = m; fR = (volatile uint32_t *)m->getVirtualAddress();
                }
        }
        if (!curSetup()) fCurReady = false;
        if (fR && !xifbBlOff()) {   // <backlight>
            gBlRegs = fR;
            const uint32_t freq = xifbBlFreq();
            const int32_t hwCur = xifbBlGet();
            uint32_t saved = 0;
            if (freq && xifbBlNvramRead(&saved)) {
                xifbBlSet(saved);
                XIFBLOG("backlight: PWM on, period %u, brightness %d -> restored %u of %d (NVRAM)",
                        freq, (int)hwCur, (unsigned)saved, (int)kXifbBlMax);
            } else {
                XIFBLOG("backlight: PWM %s, period %u, brightness %d of %d",
                        freq ? "on" : "OFF", freq, (int)hwCur, (int)kXifbBlMax);
            }
        }
        bool vram = OSDynamicCast(IOPCIDevice, provider) && xifbAddConsoleRange(provider);
        setProperty("XeGfxConsoleAperture", vram);
        setProperty("XeGfxAuxEdidBytes", static_cast<uint64_t>(fEdidLen), 32);
        setProperty("XeGfxMeasuredRefresh16", static_cast<uint64_t>(fHwHz16), 32);
        bool ok = IONDRVFramebuffer::start(provider);
        // the name is still the class name here; it becomes ".Display_boot" when the boot NDRV opens it
        XIFBLOG("IONDRVFramebuffer start %s, name %s", ok ? "ok" : "FAILED", getName());
        // a GPU's own framebuffer driver names its GPU and its slot; IONDRVFramebuffer does not, and XeGfxAGDC left
        // GFX0's framebuffer out without it (23:02 "has no IOFBDependentIndex number"). Only with the console here:
        // a framebuffer without it never comes online and must not be reported.
        if (ok && vram && !getProperty("IOFBDependentIndex")) {
            setProperty("IOFBDependentID", provider->getRegistryEntryID(), 64);
            setProperty("IOFBDependentIndex", 0ULL, 32);
            XIFBLOG("IOFBDependentID %#llx, IOFBDependentIndex 0", provider->getRegistryEntryID());
        }
        uint32_t t[13];
        int bootTi = xifbFindModeByHz(fEdidModes, fEdidModeCount, fHwHz16);
        if (ok && vram && bootTi >= 0 && !getProperty("NVRMTiming") && xifbPackNvrmTiming(fEdidModes[bootTi], t))
            if (OSData *d = OSData::withBytes(t, sizeof t)) {
                setProperty("NVRMTiming", d); d->release();
                XIFBLOG("NVRMTiming %ux%u, pixel clock %u Hz, totals %ux%u, %u.%03u Hz", t[2], t[6], t[1], t[5], t[9], t[10] / 1000, t[10] % 1000);
            }
        if (ok) ensureEdidOverride();
        return ok;
    }
    IODeviceMemory *findVRAM() override {
        IODeviceMemory *m = IONDRVFramebuffer::findVRAM();
        static unsigned n; if (++n <= 2) XIFBLOG("findVRAM %u: %s", n, m ? "found" : "none");
        return m;
    }
    // <vbl> The panel's refresh as IOFramebuffer's VBL interrupt. The boot NDRV has none, so IOFramebuffer ran its 30 Hz
    // stand-in (IOFBWaitCursorPeriod 33333333) and WindowServer composited on that beat: 2026-11-03 16:3x, fps-gaps while a
    // window was dragged: 324 of 398 frame gaps 30-34 ms, 7 at 15-19 ms -- the desktop capped at 30 frames/s with the GPU,
    // the present path and WindowServer's waits all ruled out. Here a thread call follows pipe A's frame
    // counter (0x70040, the one xifbMeasureHz reads) and calls IOFramebuffer's handler when it advances; a counter that
    // stops (pipe off) is replaced by the measured period, so a registered handler is never left without a beat.
    // Boot-arg -xeintelfbnovbl keeps the boot NDRV's answer (no VBL).
    IOFBInterruptProc fVblProc = nullptr; OSObject *fVblTarget = nullptr; void *fVblRef = nullptr;
    volatile bool fVblEnabled = false, fVblStop = false; thread_call_t fVblCall = nullptr;
    uint32_t fVblCount = 0; uint64_t fVblLastAbs = 0, fVblPeriodAbs = 0, fVblPollAbs = 0, fVblEarlyAbs = 0, fVblSpinAbs = 0;
    uint64_t fVblFired = 0, fVblSynthetic = 0; int fVblToken = 0;
    static void vblThunk(thread_call_param_t me, thread_call_param_t) { ((XeGfxIntelFramebuffer *)me)->vblTick(); }
    void vblTick() {
        if (fVblStop) return;
        const uint64_t period = __atomic_load_n(&fVblPeriodAbs, __ATOMIC_RELAXED);
        uint64_t now = mach_absolute_time();
        uint32_t c = rd(0x70040);
        // When close to the expected hardware VBlank edge, micro-poll briefly instead of re-arming a 250 us
        // thread_call (whose timer leeway overshoots VBlank by 0.5-1.5 ms and starves WindowServer).
        if (c == fVblCount && fVblLastAbs && now + fVblSpinAbs >= fVblLastAbs + period) {
            for (int k = 0; k < 40 && (c = rd(0x70040)) == fVblCount; k++) IODelay(20);
            now = mach_absolute_time();
        }
        bool fire = false;
        if (c != fVblCount) { fVblCount = c; fVblLastAbs = now; fire = true; }
        else if (now - fVblLastAbs > 2 * period) { fVblLastAbs = now; fire = true; fVblSynthetic++; }
        if (fire && fVblEnabled && fVblProc) {
            fVblProc(fVblTarget, fVblRef);
            if (++fVblFired == 600) XIFBLOG("VBL: 600 refreshes delivered (%llu from the period, the frame counter stopped)", fVblSynthetic);
        }
        // Wake 1.5 ms before the next refresh so timer coalescing never overshoots, then 250 us until spin window
        const uint64_t next = fVblLastAbs + period - fVblEarlyAbs;
        thread_call_enter_delayed(fVblCall, next > now + fVblPollAbs ? next : now + fVblPollAbs);
    }
public:
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        int off = 0;
        const uint32_t hwHz16 = fHwHz16 ? fHwHz16 : fHz16;
        if (type != kIOFBVBLInterruptType || !fR || !hwHz16 || PE_parse_boot_argn("-xeintelfbnovbl", &off, sizeof off))
            return IONDRVFramebuffer::registerForInterruptType(type, proc, target, ref, iref);
        if (fVblProc) return kIOReturnBusy;
        // thread_call_allocate_with_priority and thread_call_cancel_wait are com.apple.kpi.private: a third-party kext
        // does not link against them (2026-11-03 16:41, kmutil "could not find a kext which exports this symbol")
        if (!fVblCall) fVblCall = thread_call_allocate(vblThunk, this);
        if (!fVblCall) return IONDRVFramebuffer::registerForInterruptType(type, proc, target, ref, iref);
        const uint64_t periodNs = (65536ull * 1000000000ull) / hwHz16;
        nanoseconds_to_absolutetime(periodNs, &fVblPeriodAbs);
        nanoseconds_to_absolutetime(250000, &fVblPollAbs);
        nanoseconds_to_absolutetime(1500000, &fVblEarlyAbs);
        nanoseconds_to_absolutetime(600000, &fVblSpinAbs);
        fVblProc = proc; fVblTarget = target; fVblRef = ref; fVblEnabled = true; fVblStop = false;
        fVblCount = rd(0x70040); fVblLastAbs = mach_absolute_time();
        thread_call_enter_delayed(fVblCall, fVblLastAbs + fVblPollAbs);
        if (iref) *iref = &fVblToken;
        XIFBLOG("VBL: from pipe A's frame counter, %u.%02u Hz (period %llu us)", hwHz16 >> 16, ((hwHz16 & 0xffff) * 100) >> 16, periodNs / 1000);
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(void *iref) override {
        if (iref != &fVblToken) return IONDRVFramebuffer::unregisterInterrupt(iref);
        fVblStop = true; fVblEnabled = false;   // a tick already running sees fVblStop first and does not re-arm
        if (fVblCall) thread_call_cancel(fVblCall);
        fVblProc = nullptr; fVblTarget = nullptr; fVblRef = nullptr;
        XIFBLOG("VBL: handler removed after %llu refreshes", fVblFired);
        return kIOReturnSuccess;
    }
    IOReturn setInterruptState(void *iref, UInt32 state) override {
        if (iref != &fVblToken) return IONDRVFramebuffer::setInterruptState(iref, state);
        fVblEnabled = state != kDisabledInterruptState;
        return kIOReturnSuccess;
    }
    bool hasDDCConnect(IOIndex ci) override {
        return fRawEdidLen ? true : IONDRVFramebuffer::hasDDCConnect(ci);
    }
    IOReturn getDDCBlock(IOIndex ci, UInt32 block, IOSelect type, IOOptionBits opt, UInt8 *data, IOByteCount *len) override {
        const uint8_t *edid = fModesActive ? fEdid : fRawEdid;
        const unsigned edidLen = fModesActive ? fEdidLen : fRawEdidLen;
        if (!edidLen) return IONDRVFramebuffer::getDDCBlock(ci, block, type, opt, data, len);
        if (!data || !len || block < 1 || block > edidLen / 128) return kIOReturnUnsupported;
        const IOByteCount n = *len < 128 ? *len : 128;
        bcopy(edid + (block - 1) * 128, data, n);
        *len = n;
        return kIOReturnSuccess;
    }
    IOReturn getAttributeForConnection(IOIndex ci, IOSelect attr, uintptr_t *value) override {
        if (fEdidLen && attr == kConnectionSupportsHLDDCSense) return kIOReturnSuccess;
        if (ci == 0) {
            if (attr == kConnectionColorModesSupported || attr == kConnectionColorMode) {
                if (value) *value = 0x00000001;
                return kIOReturnSuccess;
            }
            if (attr == kConnectionColorDepthsSupported ||
                attr == kConnectionControllerDepthsSupported ||
                attr == kConnectionControllerColorDepth) {
                constexpr uintptr_t rgb8 = kIODisplayRGBColorComponentBits8;
                constexpr uintptr_t rgb10 = kIODisplayRGBColorComponentBits10;
                const bool tenOffer = offersTenBitDesktop() || offersHdr10();
                if (value) {
                    if (!tenOffer) *value = rgb8;
                    else if (attr == kConnectionControllerColorDepth)
                        *value = (fScan30 && (fCurDepth == 1 || fActiveBpc >= 10 || fHdrActive)) ? rgb10 : rgb8;
                    else *value = rgb8 | rgb10;
                }
                return kIOReturnSuccess;
            }
        }
        IOReturn r = IONDRVFramebuffer::getAttributeForConnection(ci, attr, value);
        // <backlight> the panel is the built-in display (AppleBacklightDisplay looks for this flag)
        if (attr == kConnectionFlags && value && xifbBlFreq()) {
            if (r != kIOReturnSuccess) { *value = 0; r = kIOReturnSuccess; }
            *value |= kIOConnectionBuiltIn;
        }
        return r;
    }
    // <backlight> and a TFT panel, the other half of AppleBacklightDisplay's probe
    IOReturn getAppleSense(IOIndex ci, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        if (!xifbBlFreq()) return IONDRVFramebuffer::getAppleSense(ci, senseType, primary, extended, displayType);
        if (senseType) *senseType = 0;
        if (primary) *primary = 0;
        if (extended) *extended = 0;
        if (displayType) *displayType = kPanelTFTConnect;
        return kIOReturnSuccess;
    }
    IOItemCount getDisplayModeCount() override {
        if (!fModesActive) return IONDRVFramebuffer::getDisplayModeCount();
        return 1 + fNDT;
    }
    IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override {
        if (!fModesActive) return IONDRVFramebuffer::getDisplayModes(allDisplayModes);
        if (!allDisplayModes) return kIOReturnBadArgument;
        allDisplayModes[0] = fBootMode;
        for (unsigned i = 0; i < fNDT; i++) allDisplayModes[i + 1] = (IODisplayModeID)fDT[i].detailedTimingModeID;
        return kIOReturnSuccess;
    }
    // the panel's size and refresh, and ValidForHiRes so the 2x sizes reach Displays settings (I-059 on NVRMFB)
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        if (!info) return kIOReturnBadArgument;
        if (fModesActive) {
            int idx = dtIndex(mode);
            if (idx >= 0) {
                const IODetailedTimingInformationV2 &d = fDT[idx];
                const bool hdrTwin = primary10(d);
                bzero(info, sizeof *info);
                info->maxDepthIndex = maxDesktopDepth(d);
                info->nominalWidth = d.horizontalActive;
                info->nominalHeight = d.verticalActive;
                info->refreshRate = xifbDtRefresh16(d);
                info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeValidForHiResFlag |
                              kDisplayModeAcceleratorBackedFlag | (hdrTwin ? 0 : kDisplayModeNativeFlag);
                if (!hdrTwin && dtIsBootRate(d)) info->flags |= kDisplayModeDefaultFlag;
                if (fEdidLen >= 128 && fEdid[21] && fEdid[22]) { info->imageWidth = fEdid[21] * 10; info->imageHeight = fEdid[22] * 10; }
                return kIOReturnSuccess;
            }
        }
        IOReturn r = IONDRVFramebuffer::getInformationForDisplayMode(mode, info);
        if (r != kIOReturnSuccess) return r;
        if (fHwHz16) info->refreshRate = fHwHz16;
        if (fRawEdidLen >= 128 && fRawEdid[21] && fRawEdid[22]) {
            info->imageWidth = fRawEdid[21] * 10;
            info->imageHeight = fRawEdid[22] * 10;
        }
        if (offersTenBitDesktop() || offersHdr10()) info->maxDepthIndex = 1;
        info->flags |= kDisplayModeValidForHiResFlag;
        return r;
    }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if (!info) return kIOReturnUnsupportedMode;
        if (fModesActive) {
            int idx = dtIndex(mode);
            if (idx >= 0) {
                bzero(info, sizeof *info);
                info->appleTimingID = kIOTimingIDInvalid;
                info->detailedInfo.v2 = fDT[idx];
                info->flags = kIODetailedTimingValid;
                return kIOReturnSuccess;
            }
            if (mode == fBootMode && fEdidModeCount > 0) {
                int bi = xifbFindModeByHz(fEdidModes, fEdidModeCount, fHwHz16);
                if (bi >= 0) {
                    bzero(info, sizeof *info);
                    info->appleTimingID = kIOTimingIDInvalid;
                    xifbTimingToIODT(fEdidModes[bi], (UInt32)fBootMode, &info->detailedInfo.v2);
                    info->flags = kIODetailedTimingValid;
                    return kIOReturnSuccess;
                }
            }
        }
        return IONDRVFramebuffer::getTimingInfoForDisplayMode(mode, info);
    }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override {
        if (!pi) return kIOReturnBadArgument;
        if (!fModesActive) return IONDRVFramebuffer::getPixelInformation(mode, depth, aperture, pi);
        if (aperture != kIOFBSystemAperture) return IONDRVFramebuffer::getPixelInformation(fBootMode, depth, aperture, pi);
        const bool tenOffer = offersTenBitDesktop() || offersHdr10();
        if (depth != 0 && !(depth == 1 && tenOffer)) return kIOReturnUnsupportedMode;
        const int idx = (mode != fBootMode) ? dtIndex(mode) : -1;
        if (mode != fBootMode && idx < 0) return kIOReturnUnsupportedMode;
        IOReturn r = IONDRVFramebuffer::getPixelInformation(fBootMode, 0, aperture, pi);
        if (r != kIOReturnSuccess) return r;
        const bool rgb10 = (depth == 1) || (idx >= 0 && primary10(fDT[idx]));
        if (rgb10) {
            pi->bitsPerPixel = 32;
            pi->pixelType = kIORGBDirectPixels;
            pi->componentCount = 3;
            pi->bitsPerComponent = 10;
            pi->componentMasks[0] = 0x3ff00000;
            pi->componentMasks[1] = 0x000ffc00;
            pi->componentMasks[2] = 0x000003ff;
            bzero(pi->pixelFormat, sizeof pi->pixelFormat);
            bcopy(kIO30BitDirectPixels, pi->pixelFormat, sizeof kIO30BitDirectPixels);
            pi->flags = 0;
        }
        return kIOReturnSuccess;
    }
    IOReturn connectFlags(IOIndex ci, IODisplayModeID mode, IOOptionBits *flags) override {
        if (fModesActive && mode != fBootMode) {
            int idx = dtIndex(mode);
            if (idx >= 0) {
                if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (dtIsBootRate(fDT[idx]) ? kDisplayModeDefaultFlag : 0);
                return kIOReturnSuccess;
            }
        }
        return IONDRVFramebuffer::connectFlags(ci, mode, flags);
    }
    IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override {
        if (!fModesActive) return IONDRVFramebuffer::validateDetailedTiming(description, descripSize);
        if (!description) return kIOReturnBadArgument;
        ensureEdidOverride();
        IODetailedTimingInformationV2 *d = nullptr;
        if (descripSize == sizeof(IOFBDisplayModeDescription))
            d = &((IOFBDisplayModeDescription *)description)->timingInfo.detailedInfo.v2;
        else if (descripSize == sizeof(IODetailedTimingInformationV2))
            d = (IODetailedTimingInformationV2 *)description;
        if (!d) return kIOReturnBadArgument;
        if (d->horizontalScaled || d->verticalScaled || d->horizontalScaledInset || d->verticalScaledInset) return kIOReturnUnsupportedMode;
        if (d->scalerFlags & kIOScaleRotateFlags) return kIOReturnUnsupportedMode;
        if (d->horizontalBorderLeft | d->horizontalBorderRight | d->verticalBorderTop | d->verticalBorderBottom) return kIOReturnUnsupportedMode;
        const uint32_t hz = xifbDtRoundedHz(*d);
        int mi = xifbMatchTiming(fEdidModes, fEdidModeCount, d->horizontalActive, d->verticalActive, hz);
        if (mi < 0 || (fEdidModes[mi].requiresDsc && !fEdidModes[mi].dscBppX16))
            return kIOReturnUnsupportedMode;
        if (!d->minPixelClock) d->minPixelClock = d->pixelClock;
        if (!d->maxPixelClock) d->maxPixelClock = d->pixelClock;
        if (fEdidModes[mi].requiresDsc) {
            d->dscCompressedBitsPerPixel = fEdidModes[mi].dscBppX16;
            d->dscSliceWidth = fEdidModes[mi].dscSliceWidth;
            d->dscSliceHeight = fEdidModes[mi].dscSliceHeight;
        }
        if (descripSize == sizeof(IOFBDisplayModeDescription)) {
            IODisplayModeInformation *info = &((IOFBDisplayModeDescription *)description)->info;
            info->maxDepthIndex = maxDesktopDepth(*d);
            info->nominalWidth = d->horizontalActive;
            info->nominalHeight = d->verticalActive;
            info->refreshRate = xifbDtRefresh16(*d);
            info->flags |= kDisplayModeValidForHiResFlag | kDisplayModeAcceleratorBackedFlag;
        }
        return kIOReturnSuccess;
    }
    IOReturn setDetailedTimings(OSArray *array) override {
        if (!fModesActive) return IONDRVFramebuffer::setDetailedTimings(array);
        ensureEdidOverride();
        if (!array) {
            removeProperty(kIOFBDetailedTimingsKey);
            fNDT = addHdr30Modes(seedEdidDT(0));
            return kIOReturnSuccess;
        }
        const unsigned cap = (unsigned)(sizeof fDT / sizeof fDT[0]);
        unsigned n = 0;
        const unsigned offered = array->getCount();
        for (unsigned i = 0; i < offered && n < cap; i++) {
            OSData *data = OSDynamicCast(OSData, array->getObject(i));
            if (!data || data->getLength() < sizeof(IODetailedTimingInformationV2)) continue;
            IODetailedTimingInformationV2 t;
            bcopy(data->getBytesNoCopy(), &t, sizeof t);
            const bool isHdr = t.dynamicRange == kIODynamicRangeHDR10;
            if (isHdr && !offersHdr10()) continue;
            if (!t.detailedTimingModeID || t.detailedTimingModeID == (UInt32)fBootMode || (!isHdr && dtIsBootRate(t))) continue;
            if (t.horizontalScaled || t.verticalScaled || (t.scalerFlags & kIOScaleRotateFlags)) continue;
            int mi = xifbMatchTiming(fEdidModes, fEdidModeCount, t.horizontalActive, t.verticalActive, xifbDtRoundedHz(t));
            if (mi < 0 || (fEdidModes[mi].requiresDsc && !fEdidModes[mi].dscBppX16)) continue;
            if (fEdidModes[mi].requiresDsc) {
                t.dscCompressedBitsPerPixel = fEdidModes[mi].dscBppX16;
                t.dscSliceWidth = fEdidModes[mi].dscSliceWidth;
                t.dscSliceHeight = fEdidModes[mi].dscSliceHeight;
            }
            fDT[n++] = t;
        }
        const unsigned fromMac = n;
        n = addHdr30Modes(seedEdidDT(n));
        fNDT = n;
        setProperty(kIOFBDetailedTimingsKey, array);
        setProperty("XeGfxDetailedTimings", (unsigned long long)n, 32);
        XIFBLOG("setDetailedTimings: %u installed (%u macOS, %u EDID/DisplayID+HDR; offered %u), current %#x",
                n, fromMac, n - fromMac, offered, (unsigned)fCurMode);
        return kIOReturnSuccess;
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        if (!fModesActive) return IONDRVFramebuffer::getCurrentDisplayMode(mode, depth);
        if (mode) *mode = fCurMode;
        if (depth) *depth = fCurDepth;
        return kIOReturnSuccess;
    }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        return IONDRVFramebuffer::getStartupDisplayMode(mode, depth);
    }
    IOReturn setProperties(OSObject *properties) override {
        const auto *dict = OSDynamicCast(OSDictionary, properties);
        const auto *arm = dict ? dict->getObject("XeGfxArmHighModeset") : nullptr;
        if (!arm) return IONDRVFramebuffer::setProperties(properties);
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        if (arm != kOSBooleanTrue) return kIOReturnBadArgument;
        if (!fModesActive) return kIOReturnNotReady;
        __atomic_store_n(&fHighModesetArmed, true, __ATOMIC_RELEASE);
        XIFBLOG("Display14 armed for one high refresh modeset");
        return kIOReturnSuccess;
    }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        if (!fModesActive) return IONDRVFramebuffer::setDisplayMode(mode, depth);
        const bool tenOffer = offersTenBitDesktop() || offersHdr10();
        if (depth != fBootDepth && !(depth == 1 && tenOffer)) return kIOReturnUnsupportedMode;
        const int idx = (mode != fBootMode) ? dtIndex(mode) : -1;
        if (mode != fBootMode && idx < 0) return kIOReturnUnsupportedMode;
        const bool wantHdr = offersHdr10() && idx >= 0 && fDT[idx].dynamicRange == kIODynamicRangeHDR10;
        const bool wantTen = (depth == 1 || wantHdr) && fSupports10Bpc;
        if (mode == fCurMode && depth == fCurDepth && fScan30 == wantTen && fHdrActive == wantHdr)
            return kIOReturnSuccess;
        if (!fR || !xifbC10DpClockKHz(fBootC10Pll)) return kIOReturnUnsupportedMode;

        const bool useBootLink = (mode == fBootMode) || (idx >= 0 && dtIsBootRate(fDT[idx]));
        XifbMtlScanout target = fBootScanout;
        uint64_t pixelClock = 0;
        uint32_t expectedHz = fHwHz16;
        if (useBootLink) {
            const int bi = xifbFindModeByHz(fEdidModes, fEdidModeCount, fHwHz16);
            if (bi >= 0) pixelClock = fEdidModes[bi].pixelClock;
            target.bpc = wantTen ? 10 : 8;
            target.scan30 = wantTen;
            target.hdr = wantHdr;
            target.useVscSdp = wantHdr && fSinkVscSdp;
            target.hdrMeta = fHdrMeta;
            if (wantTen ? fHaveBootDsc10 : fHaveBootDsc8) {
                target.hasDsc = true;
                target.dsc = wantTen ? fBootDsc10 : fBootDsc8;
            }
        } else {
            const auto &d = fDT[idx];
            const int mi = xifbMatchTiming(fEdidModes, fEdidModeCount, d.horizontalActive, d.verticalActive, xifbDtRoundedHz(d));
            if (mi < 0) return kIOReturnUnsupportedMode;
            const auto &timing = fEdidModes[mi];
            const uint8_t targetBpc = wantTen ? 10 : 8;
            XifbMtlMode program {};
            if (!xifbBuildMtlMode(timing, fDscCaps, 810000, fSinkLanes, program, targetBpc) ||
                program.dsc.enginePps[1] != fBootDsc[3] ||
                program.dsc.enginePps[2] != fBootDsc[4] || program.dsc.enginePps[3] != fBootDsc[5] ||
                program.dsc.enginePps[16] != fBootDsc[6])
                return kIOReturnUnsupportedMode;
            if (targetBpc == 8 && program.dsc.enginePps[0] != fBootDsc[2])
                return kIOReturnUnsupportedMode;
            target = xifbMtlHighScanout(program, fBootScanout, timing.pixelClock,
                                        targetBpc, wantTen, wantHdr, true, wantHdr && fSinkVscSdp, fHdrMeta);
            pixelClock = timing.pixelClock;
            expectedHz = timing.refresh16;
        }
        if (!useBootLink && !__atomic_load_n(&fControllerReadyPublished, __ATOMIC_ACQUIRE)) {
            XIFBLOG("Display14 deferred high refresh mode %#x before controller ready", (unsigned)mode);
            return kIOReturnNotReady;
        }
        if (!useBootLink && fRequireHighArm &&
            !__atomic_exchange_n(&fHighModesetArmed, false, __ATOMIC_ACQ_REL)) {
            XIFBLOG("Display14 rejected unarmed high refresh mode %#x", (unsigned)mode);
            return kIOReturnNotReady;
        }
        XifbMtlPort port(fR);
        uint32_t measured = 0;
        auto result = xifbMtlSwitchScanout(port, target, fActiveC10Pll, pixelClock, expectedHz, fHz16, measured);
        if (result == XifbMtlScanoutResult::restored && wantTen && !wantHdr && fHaveBootDsc8) {
            XIFBLOG("Display14 10 bpc link modeset %#x restored -- retrying 8 bpc link with 30-bit scanout", (unsigned)mode);
            target.bpc = 8;
            target.dsc = fBootDsc8;
            target.hasDsc = true;
            result = xifbMtlSwitchScanout(port, target, fActiveC10Pll, pixelClock, expectedHz, fHz16, measured);
        }
        setProperty("XeGfxModesetResult", static_cast<uint64_t>(result), 32);
        XIFBLOG("Display14 modeset %#x depth=%u bpc=%u scan30=%u hdr=%u: result %u, frame counter %u.%02u Hz",
                (unsigned)mode, (unsigned)depth, (unsigned)target.bpc, (unsigned)target.scan30,
                (unsigned)target.hdr, (unsigned)result, measured >> 16, (measured & 0xffffu) * 100u >> 16);
        if (result != XifbMtlScanoutResult::applied) {
            if (result == XifbMtlScanoutResult::restoreFailed) {
                setProperty("XeGfxMeasuredRefresh16", 0ULL, 32);
                removeProperty("XeGfxCurrentRefreshHz");
            }
            return result == XifbMtlScanoutResult::cdclkTooLow ? kIOReturnUnsupportedMode : kIOReturnIOError;
        }

        fActiveC10Pll = target.pll;
        fCurMode = mode; fCurDepth = depth; fHz16 = measured;
        __atomic_store_n(&fScan30, target.scan30, __ATOMIC_RELEASE);
        fActiveBpc = target.bpc;
        fHdrActive = target.hdr;
        uint64_t period = 0;
        nanoseconds_to_absolutetime(65536ull * 1000000000ull / measured, &period);
        __atomic_store_n(&fVblPeriodAbs, period, __ATOMIC_RELAXED);
        IOPixelInformation desc = {};
        const bool described = getPixelInformation(mode, depth, kIOFBSystemAperture, &desc) == kIOReturnSuccess;
        setProperty("XeGfxCurrentModeID", static_cast<uint64_t>(fCurMode), 32);
        setProperty("XeGfxCurrentRefreshHz", static_cast<uint64_t>((measured + 0x8000u) >> 16), 32);
        setProperty("XeGfxMeasuredRefresh16", static_cast<uint64_t>(measured), 32);
        setProperty("XeGfxDesktopDepth", static_cast<uint64_t>(depth), 32);
        setProperty("XeGfxDesktopBpc", static_cast<uint64_t>(described ? desc.bitsPerComponent : 0), 32);
        setProperty("XeGfxScan30", static_cast<uint64_t>(fScan30 ? 1u : 0u), 32);
        setProperty("XeGfxLinkBpc", static_cast<uint64_t>(fActiveBpc), 32);
        setProperty("XeGfxHDRActive", static_cast<uint64_t>(fHdrActive ? 1u : 0u), 32);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(XeGfxIntelFramebuffer, IONDRVFramebuffer)

// <backlight> The brightness parameter of the built-in panel's IODisplay. Matches the PNLF device (APP0002), so IODisplay
// finds it under the "backlight" service; it serves only displays on XeGfxIntelFramebuffer.
class XeGfxBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(XeGfxBacklight)
    IODisplay *fDisplay = nullptr;
    OSDictionary *fParameters = nullptr;
    IOLock *fLock = nullptr;
    thread_call_t fPersist = nullptr;
    XifbBacklightState fState {};
    volatile bool fStopping = false;

    static XifbBlKey classifyKey(const OSSymbol *name) {
        if (name == gIODisplayBrightnessKey) return XifbBlKey::Brightness;
        if (name == gIODisplayLinearBrightnessKey) return XifbBlKey::LinearBrightness;
        if (name == gIODisplayBrightnessProbeKey) return XifbBlKey::BrightnessProbe;
        if (name == gIODisplayLinearBrightnessProbeKey) return XifbBlKey::LinearBrightnessProbe;
        return XifbBlKey::Other;
    }
    static const OSSymbol *pairedKey(XifbBlKey k) {
        switch (k) {
        case XifbBlKey::Brightness: return gIODisplayLinearBrightnessKey;
        case XifbBlKey::LinearBrightness: return gIODisplayBrightnessKey;
        case XifbBlKey::BrightnessProbe: return gIODisplayLinearBrightnessProbeKey;
        case XifbBlKey::LinearBrightnessProbe: return gIODisplayBrightnessProbeKey;
        default: return nullptr;
        }
    }
    void schedulePersist(uint64_t deadline) {
        if (!fPersist || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        retain();
        if (thread_call_enter_delayed(fPersist, deadline)) release();
    }
    static void persistFire(thread_call_param_t p, thread_call_param_t) {
        auto *me = static_cast<XeGfxBacklight *>(p);
        me->runPersist();
        me->release();
    }
    void runPersist() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        int32_t target = -1;
        uint64_t deadline = 0;
        if (fLock) IOLockLock(fLock);
        if (fState.persistPending >= 0 && fState.persistPending == fState.userLevel) {
            target = fState.persistPending;
            deadline = fState.persistDeadline;
        }
        if (fLock) IOLockUnlock(fLock);
        if (target < 0) return;

        if (mach_absolute_time() < deadline) {
            schedulePersist(deadline);
            return;
        }
        if (xifbBlNvramWrite((uint32_t)target)) {
            if (fLock) IOLockLock(fLock);
            if (fState.persistPending == target) fState.persistPending = -1;
            if (fLock) IOLockUnlock(fLock);
            setProperty("XeGfxBacklightSaved", (unsigned long long)(uint32_t)target, 32);
            XIFBLOG("backlight: saved %d of %d to NVRAM (%s)", (int)target, (int)kXifbBlMax, XIFB_BL_NV_VAR);
        } else {
            uint64_t retry = 0;
            clock_interval_to_deadline((uint32_t)kXifbBlSaveDelaySec, kSecondScale, &retry);
            if (fLock) IOLockLock(fLock);
            fState.persistDeadline = retry;
            if (fLock) IOLockUnlock(fLock);
            schedulePersist(retry);
        }
    }
public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        return !xegfx_fb_boot_enabled() || xifbBlOff() ? nullptr : IODisplayParameterHandler::probe(provider, score);
    }
    bool start(IOService *provider) override {
        if (!IODisplayParameterHandler::start(provider)) return false;
        fLock = IOLockAlloc();
        fPersist = thread_call_allocate(persistFire, this);
        uint32_t saved = 0;
        if (xifbBlNvramRead(&saved)) {
            xifbBlInit(fState, true, saved, kXifbBlMax);
            setProperty("XeGfxBacklightSaved", (unsigned long long)saved, 32);
        }
        registerService();
        XIFBLOG("backlight: handler on %s (nvram saved=%u level=%d)",
                provider->getName(), fState.haveSaved ? 1u : 0u, (int)fState.userLevel);
        return true;
    }
    void stop(IOService *provider) override {
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        if (fPersist && thread_call_cancel(fPersist)) release();
        IODisplayParameterHandler::stop(provider);
    }
    void free() override {
        OSDictionary *params = nullptr;
        if (fLock) IOLockLock(fLock);
        params = fParameters;
        fParameters = nullptr;
        if (fLock) IOLockUnlock(fLock);
        OSSafeReleaseNULL(params);
        IODisplayParameterHandler::free();
    }
    bool setDisplay(IODisplay *display) override {
        IODisplayConnect *c = display ? display->getConnection() : nullptr;
        if (!c || !OSDynamicCast(XeGfxIntelFramebuffer, c->getFramebuffer())) return false;
        const int32_t hwCur = xifbBlGet();
        if (hwCur < 0) { XIFBLOG("backlight: PWM not reachable, no brightness for %s", display->getName()); return false; }

        uint32_t saved = 0;
        bool needNvramCheck = false;
        if (fLock) IOLockLock(fLock);
        needNvramCheck = !fState.initialized;
        if (fLock) IOLockUnlock(fLock);
        const bool hasSaved = needNvramCheck && xifbBlNvramRead(&saved);

        int32_t initial = hwCur;
        bool haveSaved = false;
        if (fLock) IOLockLock(fLock);
        if (!fState.initialized) xifbBlInit(fState, hasSaved, saved, hwCur);
        initial = fState.userLevel;
        haveSaved = fState.haveSaved;
        if (fLock) IOLockUnlock(fLock);

        OSObject *old = display->copyProperty(gIODisplayParametersKey);
        OSDictionary *params = OSDynamicCast(OSDictionary, old) ? OSDictionary::withDictionary((OSDictionary *)old)
                                                                : OSDictionary::withCapacity(4);
        OSSafeReleaseNULL(old);
        if (!params) return false;
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, kXifbBlMax);
        IODisplay::setParameter(params, gIODisplayBrightnessKey, initial);
        IODisplay::addParameter(params, gIODisplayLinearBrightnessKey, 0, kXifbBlMax);
        IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, initial);
        IODisplay::addParameter(params, gIODisplayBrightnessProbeKey, 0, kXifbBlMax);
        IODisplay::setParameter(params, gIODisplayBrightnessProbeKey, initial);
        IODisplay::addParameter(params, gIODisplayLinearBrightnessProbeKey, 0, kXifbBlMax);
        IODisplay::setParameter(params, gIODisplayLinearBrightnessProbeKey, initial);
        display->setProperty(gIODisplayParametersKey, params);

        OSDictionary *replaced = nullptr;
        if (fLock) IOLockLock(fLock);
        replaced = fParameters;
        fParameters = params;
        if (fLock) IOLockUnlock(fLock);
        OSSafeReleaseNULL(replaced);

        fDisplay = display;
        xifbBlSet((uint32_t)initial);
        setProperty("XeGfxBacklightLevel", (unsigned long long)(uint32_t)initial, 32);
        XIFBLOG("backlight: brightness %d of %d on %s (saved=%u)", (int)initial, (int)kXifbBlMax, display->getName(), haveSaved ? 1u : 0u);
        return true;
    }
    bool doIntegerSet(OSDictionary *params, const OSSymbol *name, UInt32 value) override {
        const XifbBlKey key = classifyKey(name);
        if (key == XifbBlKey::Other) {
            static unsigned m; if (m++ < 12) XIFBLOG("backlight: not ours: %s = %u", name ? name->getCStringNoCopy() : "?", (unsigned)value);
            return false;
        }
        const bool hasValueKey = params && params->getObject("value") != nullptr;
        uint64_t deadline = 0;
        clock_interval_to_deadline((uint32_t)kXifbBlSaveDelaySec, kSecondScale, &deadline);

        XifbBlDecision dec {};
        OSDictionary *dict = nullptr;
        int32_t userTarget = 0;
        if (fLock) IOLockLock(fLock);
        dec = xifbBlHandleSet(fState, key, (uint32_t)value, hasValueKey, deadline);
        userTarget = fState.userLevel;
        if ((dec.syncSelfKey || dec.syncOtherKey) && fParameters) {
            dict = fParameters;
            dict->retain();
        }
        if (fLock) IOLockUnlock(fLock);

        if (dict) {
            if (dec.syncSelfKey && name) IODisplay::setParameter(dict, name, dec.syncLevel);
            if (dec.syncOtherKey) {
                const OSSymbol *other = pairedKey(key);
                if (other) IODisplay::setParameter(dict, other, dec.syncLevel);
            }
            dict->release();
        }
        if (dec.isProbe) return dict != nullptr;

        if (dec.startupDefault) {
            static unsigned sd; if (sd++ < 6)
                XIFBLOG("backlight: %s = %u clamped to saved %d (start-up default, not saved)",
                        name->getCStringNoCopy(), (unsigned)value, (int)userTarget);
        } else {
            static unsigned n; if (n++ < 40 || n % 200 == 0)
                XIFBLOG("backlight: %s (%s) = %u -> %d of %d (target=%d) [%u]",
                        name->getCStringNoCopy(), dec.isUserRequest ? "user" : "power",
                        (unsigned)value, (int)dec.applyLevel, (int)kXifbBlMax, (int)userTarget, n);
        }

        const bool ok = !dec.applyPwm || xifbBlSet((uint32_t)dec.applyLevel);
        if (ok && dec.isUserRequest)
            setProperty("XeGfxBacklightLevel", (unsigned long long)(uint32_t)userTarget, 32);
        if (ok && dec.schedulePersist) schedulePersist(deadline);
        return ok;
    }
    bool doDataSet(const OSSymbol *name, OSData *value) override { return false; }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(XeGfxBacklight, IODisplayParameterHandler)
// </backlight>
