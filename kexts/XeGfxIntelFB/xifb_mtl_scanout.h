// Switch the existing Pipe A scanout, supporting 8/10 bpc DSC PPS updates,
// 30-bit XRGB2101010 scanout, and DP 1.4a HDR10 static metadata / VSC SDPs.
#pragma once

#include "xifb_mtl_link.h"
#include "xifb_mtl_cdclk.h"
#include "xifb_mtl_mode.h"

struct XifbHdrMeta {
    uint16_t primaryX[3];
    uint16_t primaryY[3];
    uint16_t whiteX, whiteY;
    uint16_t maxLum, minLum;
    uint16_t maxCll, maxFall;
};

struct XifbMtlScanout {
    uint32_t timing[10];
    uint32_t linetime;
    XifbC10Pll pll;
    XifbMtlCdclk cdclk;
    uint8_t bpc = 8;
    bool scan30 = false;
    bool hdr = false;
    bool useVscSdp = false;
    bool hasDsc = false;
    XifbDscProgram dsc {};
    XifbHdrMeta hdrMeta {};
};

constexpr uint32_t xifbMtlTimingRegs[] = {
    0x60000, 0x60004, 0x60008, 0x6000c, 0x60010, 0x60014,
    0x60030, 0x60034, 0x60040, 0x60044
};

// Display 14 (Meteor Lake) Pipe A / Transcoder A register constants (verified against i915/drm-kmod).
constexpr uint32_t XIFB_REG_PIPE_MISC_A     = 0x70030u;
constexpr uint32_t XIFB_REG_TRANS_DDI_A     = 0x60400u;
constexpr uint32_t XIFB_REG_TRANS_MSA_A     = 0x60410u;
constexpr uint32_t XIFB_REG_VIDEO_DIP_CTL_A = 0x60200u;
constexpr uint32_t XIFB_REG_VIDEO_DIP_GMP_A = 0x602e0u; // DP HDR Static Metadata InfoFrame SDP (9 dwords)
constexpr uint32_t XIFB_REG_VIDEO_DIP_VSC_A = 0x60320u; // DP VSC SDP for BT.2020 colorimetry (9 dwords)
constexpr uint32_t XIFB_REG_VIDEO_DIP_PPS_A = 0x60350u; // DP DSC PPS SDP (33 dwords = 4 B header + 128 B PPS)
constexpr uint32_t XIFB_REG_DSS_CTL1_A      = 0x78000u;
constexpr uint32_t XIFB_REG_DSS_CTL2_A      = 0x78004u;
constexpr uint32_t XIFB_REG_DSC0_PPS0_A     = 0x78070u;
constexpr uint32_t XIFB_REG_DSC1_PPS0_A     = 0x78170u;
constexpr uint32_t XIFB_REG_DSC0_THRESH0_A  = 0x78054u;
constexpr uint32_t XIFB_REG_DSC1_THRESH0_A  = 0x78154u;
constexpr uint32_t XIFB_REG_DSC0_RANGE0_A   = 0x78008u;
constexpr uint32_t XIFB_REG_DSC1_RANGE0_A   = 0x78108u;

constexpr uint32_t XIFB_PLANE_FMT_MASK      = 0x1fu << 23;
constexpr uint32_t XIFB_PLANE_FMT_XRGB8888  = 4u << 24;
constexpr uint32_t XIFB_PLANE_FMT_XRGB2101010 = 2u << 24;
constexpr uint32_t XIFB_PLANE_ORDER_RGBX    = 1u << 20;

constexpr uint32_t XIFB_PIPE_MISC_BPC_MASK  = 7u << 5;
constexpr uint32_t XIFB_PIPE_MISC_BPC_8     = 0u << 5;
constexpr uint32_t XIFB_PIPE_MISC_BPC_10    = 1u << 5;
constexpr uint32_t XIFB_PIPE_MISC_HDR_PREC  = 1u << 23;

constexpr uint32_t XIFB_TRANS_DDI_BPC_MASK  = 7u << 20;
constexpr uint32_t XIFB_TRANS_DDI_BPC_8     = 0u << 20;
constexpr uint32_t XIFB_TRANS_DDI_BPC_10    = 1u << 20;

constexpr uint32_t XIFB_MSA_BPC_MASK        = 7u << 5;
constexpr uint32_t XIFB_MSA_BPC_8           = 1u << 5;
constexpr uint32_t XIFB_MSA_BPC_10          = 2u << 5;
constexpr uint32_t XIFB_MSA_COLOR_VSC_SDP   = 1u << 14;

constexpr uint32_t XIFB_VDIP_ENABLE_GMP     = 1u << 4;
constexpr uint32_t XIFB_VDIP_ENABLE_VSC     = 1u << 20;
constexpr uint32_t XIFB_VDIP_ENABLE_PPS     = 1u << 24;
constexpr uint32_t XIFB_VDIP_VSC_HW_DATA_SW_HEA = 2u << 25;
constexpr uint32_t XIFB_VDIP_VSC_SELECT_MASK    = 3u << 25;

enum class XifbMtlScanoutResult { applied, invalidState, cdclkTooLow, restored, restoreFailed };

static inline uint32_t xifbPackLe32(const uint8_t *b)
{
    return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
           (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
}

// Pack DP 1.4a Table 2-100/2-101 HDR Static Metadata InfoFrame SDP (36 bytes = 9 dwords).
static inline void xifbPackDpHdrSdp(const XifbHdrMeta &m, uint32_t out[9])
{
    uint8_t p[36] = {};
    // SDP header: HB0=0x00, HB1=0x87 (CTA DRM), HB2=0x1d (30-1), HB3=0x4c (ver 1.3 << 2)
    p[0] = 0x00; p[1] = 0x87; p[2] = 0x1d; p[3] = 0x4c;
    // DB0..DB1: CTA header version=1, length=26
    p[4] = 0x01; p[5] = 0x1a;
    // DB2..DB3: EOTF = ST 2084 (PQ = 2), Static Metadata Descriptor ID = 0 (Type 1)
    p[6] = 0x02; p[7] = 0x00;
    auto put16 = [&](unsigned off, uint16_t v) {
        p[off] = static_cast<uint8_t>(v & 0xffu);
        p[off + 1] = static_cast<uint8_t>(v >> 8);
    };
    put16(8,  m.primaryX[0]); put16(10, m.primaryY[0]);
    put16(12, m.primaryX[1]); put16(14, m.primaryY[1]);
    put16(16, m.primaryX[2]); put16(18, m.primaryY[2]);
    put16(20, m.whiteX);      put16(22, m.whiteY);
    put16(24, m.maxLum);      put16(26, m.minLum);
    put16(28, m.maxCll);      put16(30, m.maxFall);
    for (unsigned i = 0; i < 9; ++i) out[i] = xifbPackLe32(p + i * 4);
}

// Pack DP 1.4a Table 2-119 VSC SDP for RGB BT.2020 full-range 8/10 bpc (36 bytes = 9 dwords).
static inline void xifbPackDpVscBt2020Sdp(uint8_t bpc, uint32_t out[9])
{
    uint8_t p[36] = {};
    p[0] = 0x00; p[1] = 0x07; p[2] = 0x05; p[3] = 0x13;
    p[4 + 16] = 0x06; // pixel encoding RGB (0 << 4) | ITU-R BT.2020 RGB (6)
    p[4 + 17] = (bpc == 10) ? 0x02u : 0x01u; // VESA full range (0 << 7) | bpc code
    p[4 + 18] = 0x00; // content type: undefined
    for (unsigned i = 0; i < 9; ++i) out[i] = xifbPackLe32(p + i * 4);
}

template <typename Port>
void xifbMtlWriteDipPps(Port &port, const uint8_t sinkPps[128])
{
    uint32_t ctl = port.read(XIFB_REG_VIDEO_DIP_CTL_A);
    ctl &= ~XIFB_VDIP_ENABLE_PPS;
    port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
    // DP 1.4 Table 2-123 SDP header: HB0=0x00, HB1=0x10 (DP_SDP_PPS), HB2=0x7f (128-1), HB3=0x00
    port.write(XIFB_REG_VIDEO_DIP_PPS_A, 0x007f1000u);
    for (unsigned i = 0; i < 32; ++i)
        port.write(XIFB_REG_VIDEO_DIP_PPS_A + (i + 1u) * 4u, xifbPackLe32(sinkPps + i * 4u));
    ctl |= XIFB_VDIP_ENABLE_PPS;
    port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
    (void)port.read(XIFB_REG_VIDEO_DIP_CTL_A);
}

template <typename Port>
void xifbMtlWriteDscEngines(Port &port, const XifbDscProgram &dsc)
{
    const unsigned engines = dsc.engineCount >= 2 ? 2u : 1u;
    for (unsigned e = 0; e < engines; ++e) {
        const uint32_t ppsBase = e == 0 ? XIFB_REG_DSC0_PPS0_A : XIFB_REG_DSC1_PPS0_A;
        const uint32_t thrBase = e == 0 ? XIFB_REG_DSC0_THRESH0_A : XIFB_REG_DSC1_THRESH0_A;
        const uint32_t rngBase = e == 0 ? XIFB_REG_DSC0_RANGE0_A : XIFB_REG_DSC1_RANGE0_A;
        for (unsigned i = 0; i <= 10; ++i)
            port.write(ppsBase + i * 4u, dsc.enginePps[i]);
        port.write(ppsBase + 16u * 4u, dsc.enginePps[16]);
        port.write(ppsBase + 17u * 4u, dsc.enginePps[17]);
        port.write(ppsBase + 18u * 4u, dsc.enginePps[18]);
        for (unsigned i = 0; i < 4; ++i)
            port.write(thrBase + i * 4u, dsc.thresholds[i]);
        for (unsigned i = 0; i < 8; ++i)
            port.write(rngBase + i * 4u, dsc.ranges[i]);
    }
    const uint32_t dss1 = engines >= 2 ? (1u << 30) : 0u; // JOINER_ENABLE
    const uint32_t dss2 = (1u << 31) | (engines >= 2 ? (1u << 15) : 0u); // VDSC0_ENABLE | VDSC1_ENABLE
    port.write(XIFB_REG_DSS_CTL1_A, dss1);
    port.write(XIFB_REG_DSS_CTL2_A, dss2);
}

template <typename Port>
void xifbMtlWriteHdrSdp(Port &port, bool enable, const XifbHdrMeta &meta, uint8_t bpc, bool useVsc)
{
    uint32_t ctl = port.read(XIFB_REG_VIDEO_DIP_CTL_A);
    ctl &= ~XIFB_VDIP_ENABLE_GMP;
    if (!enable || !useVsc) ctl &= ~XIFB_VDIP_ENABLE_VSC;
    port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
    if (enable) {
        uint32_t gmp[9] = {};
        xifbPackDpHdrSdp(meta, gmp);
        for (unsigned i = 0; i < 9; ++i)
            port.write(XIFB_REG_VIDEO_DIP_GMP_A + i * 4u, gmp[i]);
        ctl |= XIFB_VDIP_ENABLE_GMP;
        if (useVsc) {
            uint32_t vsc[9] = {};
            xifbPackDpVscBt2020Sdp(bpc, vsc);
            for (unsigned i = 0; i < 9; ++i)
                port.write(XIFB_REG_VIDEO_DIP_VSC_A + i * 4u, vsc[i]);
            ctl = (ctl & ~XIFB_VDIP_VSC_SELECT_MASK) | XIFB_VDIP_VSC_HW_DATA_SW_HEA | XIFB_VDIP_ENABLE_VSC;
        }
        port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
    }
    (void)port.read(XIFB_REG_VIDEO_DIP_CTL_A);
}

template <typename Port>
XifbMtlScanout xifbMtlReadScanout(Port &port, const XifbC10Pll &pll)
{
    XifbMtlScanout saved {};
    for (unsigned i = 0; i < sizeof xifbMtlTimingRegs / sizeof xifbMtlTimingRegs[0]; ++i)
        saved.timing[i] = port.read(xifbMtlTimingRegs[i]);
    saved.linetime = port.read(0x45270);
    saved.pll = pll;
    saved.cdclk = xifbMtlReadCdclk(port);
    const uint32_t func = port.read(XIFB_REG_TRANS_DDI_A);
    saved.bpc = ((func & XIFB_TRANS_DDI_BPC_MASK) == XIFB_TRANS_DDI_BPC_10) ? 10 : 8;
    const uint32_t pctl = port.read(0x70180);
    saved.scan30 = (pctl & XIFB_PLANE_FMT_MASK) == XIFB_PLANE_FMT_XRGB2101010;
    saved.hdr = (port.read(XIFB_REG_VIDEO_DIP_CTL_A) & XIFB_VDIP_ENABLE_GMP) != 0;
    return saved;
}

static inline XifbMtlScanout xifbMtlHighScanout(const XifbMtlMode &mode, const XifbMtlScanout &boot,
                                                uint64_t pixelClockHz = 0, uint8_t bpc = 8,
                                                bool scan30 = false, bool hdr = false,
                                                bool hasDsc = false, bool useVscSdp = false,
                                                const XifbHdrMeta &hdrMeta = {})
{
    // GOP HBLANK/VBLANK use total in the upper and blank start in the lower half.
    const uint32_t hBlank = (mode.hTotal & 0xffff0000u) | (boot.timing[1] & 0xffffu);
    const uint32_t vBlank = (mode.vTotal & 0xffff0000u) | (boot.timing[4] & 0xffffu);
    const uint32_t hTotalPixels = (mode.hTotal >> 16) + 1u;
    const uint32_t lt = pixelClockHz
        ? static_cast<uint32_t>((8000000ull * hTotalPixels + pixelClockHz - 1ull) / pixelClockHz)
        : (boot.linetime & 0x1ffu);
    const uint32_t linetime = (boot.linetime & ~0x1ffu) | (lt > 0x1ffu ? 0x1ffu : lt);
    XifbMtlScanout out {};
    const uint32_t t[10] = {mode.hTotal, hBlank, mode.hSync, mode.vTotal, vBlank, mode.vSync,
                            mode.dataM, mode.dataN, mode.linkM, mode.linkN};
    for (unsigned i = 0; i < 10; ++i) out.timing[i] = t[i];
    out.linetime = linetime;
    out.pll = xifbC10Hbr3();
    out.cdclk = xifbMtlHighCdclk(boot.cdclk);
    out.bpc = bpc;
    out.scan30 = scan30;
    out.hdr = hdr;
    out.useVscSdp = useVscSdp;
    out.hasDsc = hasDsc;
    if (hasDsc) out.dsc = mode.dsc;
    out.hdrMeta = hdrMeta;
    return out;
}

template <typename Port>
XifbMtlScanoutResult xifbMtlSwitchScanout(Port &port, const XifbMtlScanout &target,
                                        const XifbC10Pll &currentPll, uint64_t pixelClockHz,
                                        uint32_t refresh16, uint32_t previousRefresh16, uint32_t &measured16)
{
    constexpr uint32_t pipe = 0x70008, ddi = 0x64000, func = XIFB_REG_TRANS_DDI_A, transport = 0x60540;
    constexpr uint32_t plane = 0x70180, surface = 0x7019c, cursor = 0x70080, cursorBase = 0x70084;
    constexpr uint32_t enable = 1u << 31, active = 1u << 30;
    const uint32_t pipeConfig = port.read(pipe), funcConfig = port.read(func);
    const uint32_t ddiConfig = port.read(ddi), transportConfig = port.read(transport);
    const uint32_t pipeMiscOrig = port.read(XIFB_REG_PIPE_MISC_A);
    const uint32_t msaOrig = port.read(XIFB_REG_TRANS_MSA_A);
    const uint32_t dipCtlOrig = port.read(XIFB_REG_VIDEO_DIP_CTL_A);
    const uint32_t oldRate = xifbC10DpClockKHz(currentPll);
    const uint32_t newRate = xifbC10DpClockKHz(target.pll);
    if ((pipeConfig & (enable | active)) != (enable | active) || !(funcConfig & enable) ||
        !(ddiConfig & enable) || !(transportConfig & enable) || !refresh16 || !previousRefresh16 ||
        !oldRate || !newRate || port.read(0x64030) != oldRate)
        return XifbMtlScanoutResult::invalidState;

    // The existing stream uses two VDSC engines at one pixel per CDCLK per engine.
    // Feed a mode only when those engines are active and the actual CDCLK is sufficient.
    const uint32_t cdclkKHz = ((target.cdclk.ctl & 0x7ffu) + 2u) * 500u;
    if ((port.read(XIFB_REG_DSS_CTL2_A) & 0x80008000u) != 0x80008000u)
        return XifbMtlScanoutResult::invalidState;
    if (pixelClockHz > 2000ull * cdclkKHz)
        return XifbMtlScanoutResult::cdclkTooLow;

    const auto original = xifbMtlReadScanout(port, currentPll);
    const uint32_t planeConfig = port.read(plane), cursorConfig = port.read(cursor);
    const uint32_t scanoutSurface = port.read(surface), scanoutCursor = port.read(cursorBase);

    // Save raw DSC0/1 + DIP PPS state so rollback restores bit-for-bit original hardware state.
    struct SavedDsc {
        uint32_t dss1, dss2;
        uint32_t pps[2][19];
        uint32_t thr[2][4];
        uint32_t rng[2][8];
        uint32_t dipPps[33];
    } savedDsc {};
    const bool changeDsc = target.hasDsc && (target.bpc != original.bpc ||
                           port.read(XIFB_REG_DSC0_PPS0_A) != target.dsc.enginePps[0]);
    if (changeDsc) {
        savedDsc.dss1 = port.read(XIFB_REG_DSS_CTL1_A);
        savedDsc.dss2 = port.read(XIFB_REG_DSS_CTL2_A);
        for (unsigned e = 0; e < 2; ++e) {
            const uint32_t ppsBase = e == 0 ? XIFB_REG_DSC0_PPS0_A : XIFB_REG_DSC1_PPS0_A;
            const uint32_t thrBase = e == 0 ? XIFB_REG_DSC0_THRESH0_A : XIFB_REG_DSC1_THRESH0_A;
            const uint32_t rngBase = e == 0 ? XIFB_REG_DSC0_RANGE0_A : XIFB_REG_DSC1_RANGE0_A;
            for (unsigned i = 0; i <= 10; ++i) savedDsc.pps[e][i] = port.read(ppsBase + i * 4u);
            savedDsc.pps[e][16] = port.read(ppsBase + 16u * 4u);
            savedDsc.pps[e][17] = port.read(ppsBase + 17u * 4u);
            savedDsc.pps[e][18] = port.read(ppsBase + 18u * 4u);
            for (unsigned i = 0; i < 4; ++i) savedDsc.thr[e][i] = port.read(thrBase + i * 4u);
            for (unsigned i = 0; i < 8; ++i) savedDsc.rng[e][i] = port.read(rngBase + i * 4u);
        }
        for (unsigned i = 0; i < 33; ++i)
            savedDsc.dipPps[i] = port.read(XIFB_REG_VIDEO_DIP_PPS_A + i * 4u);
    }

    auto restoreSavedDsc = [&] {
        for (unsigned e = 0; e < 2; ++e) {
            const uint32_t ppsBase = e == 0 ? XIFB_REG_DSC0_PPS0_A : XIFB_REG_DSC1_PPS0_A;
            const uint32_t thrBase = e == 0 ? XIFB_REG_DSC0_THRESH0_A : XIFB_REG_DSC1_THRESH0_A;
            const uint32_t rngBase = e == 0 ? XIFB_REG_DSC0_RANGE0_A : XIFB_REG_DSC1_RANGE0_A;
            for (unsigned i = 0; i <= 10; ++i) port.write(ppsBase + i * 4u, savedDsc.pps[e][i]);
            port.write(ppsBase + 16u * 4u, savedDsc.pps[e][16]);
            port.write(ppsBase + 17u * 4u, savedDsc.pps[e][17]);
            port.write(ppsBase + 18u * 4u, savedDsc.pps[e][18]);
            for (unsigned i = 0; i < 4; ++i) port.write(thrBase + i * 4u, savedDsc.thr[e][i]);
            for (unsigned i = 0; i < 8; ++i) port.write(rngBase + i * 4u, savedDsc.rng[e][i]);
        }
        port.write(XIFB_REG_DSS_CTL1_A, savedDsc.dss1);
        port.write(XIFB_REG_DSS_CTL2_A, savedDsc.dss2);
    };
    auto restoreSavedDipPps = [&] {
        uint32_t ctl = port.read(XIFB_REG_VIDEO_DIP_CTL_A) & ~XIFB_VDIP_ENABLE_PPS;
        port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
        for (unsigned i = 0; i < 33; ++i)
            port.write(XIFB_REG_VIDEO_DIP_PPS_A + i * 4u, savedDsc.dipPps[i]);
        if (dipCtlOrig & XIFB_VDIP_ENABLE_PPS) ctl |= XIFB_VDIP_ENABLE_PPS;
        port.write(XIFB_REG_VIDEO_DIP_CTL_A, ctl);
        (void)port.read(XIFB_REG_VIDEO_DIP_CTL_A);
    };

    auto enablePlanes = [&](bool scan30) {
        const uint32_t pctl = (planeConfig & ~(XIFB_PLANE_FMT_MASK | XIFB_PLANE_ORDER_RGBX)) |
                              (scan30 ? XIFB_PLANE_FMT_XRGB2101010 : XIFB_PLANE_FMT_XRGB8888);
        port.write(plane, pctl);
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
        if (changeDsc) {
            port.write(XIFB_REG_VIDEO_DIP_CTL_A,
                       port.read(XIFB_REG_VIDEO_DIP_CTL_A) & ~(XIFB_VDIP_ENABLE_PPS | XIFB_VDIP_ENABLE_GMP));
            port.write(XIFB_REG_DSS_CTL1_A, 0);
            port.write(XIFB_REG_DSS_CTL2_A, 0);
        }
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

        const uint32_t targetFunc = (funcConfig & ~XIFB_TRANS_DDI_BPC_MASK) |
                                    (mode.bpc == 10 ? XIFB_TRANS_DDI_BPC_10 : XIFB_TRANS_DDI_BPC_8);
        const uint32_t targetPipeMisc = (pipeMiscOrig & ~(XIFB_PIPE_MISC_BPC_MASK | XIFB_PIPE_MISC_HDR_PREC)) |
                                        (mode.bpc == 10 ? XIFB_PIPE_MISC_BPC_10 : XIFB_PIPE_MISC_BPC_8) |
                                        (mode.hdr ? XIFB_PIPE_MISC_HDR_PREC : 0u);
        const uint32_t targetMsa = (msaOrig & ~(XIFB_MSA_BPC_MASK | XIFB_MSA_COLOR_VSC_SDP)) |
                                   (mode.bpc == 10 ? XIFB_MSA_BPC_10 : XIFB_MSA_BPC_8) |
                                   ((mode.hdr && mode.useVscSdp) ? XIFB_MSA_COLOR_VSC_SDP : 0u);

        const auto link = xifbTrainMtlLink(port, mode.pll, ddiConfig, transportConfig, targetFunc);
        if (link != XifbMtlLinkResult::trained) return fail("link training", static_cast<unsigned>(link));

        if (changeDsc) {
            if (!recovering && mode.hasDsc) {
                xifbMtlWriteDipPps(port, mode.dsc.sinkPps);
                xifbMtlWriteDscEngines(port, mode.dsc);
            } else {
                restoreSavedDipPps();
                restoreSavedDsc();
            }
        }
        port.write(XIFB_REG_PIPE_MISC_A, recovering ? pipeMiscOrig : targetPipeMisc);
        port.write(XIFB_REG_TRANS_MSA_A, recovering ? msaOrig : targetMsa);

        port.write(pipe, pipeConfig & ~active);
        if (!port.wait(pipe, active, active, 50000)) return fail("pipe enable");
        // Keep Plane 1 in original.scan30 format while scanoutSurface still holds pixels
        // from before this modeset: switching PLANE_CTL to XRGB2101010 over an 8-bit ARGB8888
        // buffer turns alpha=0xff black pixels solid red for the ~500 ms refresh16() window.
        // XeGfxAccel atomically switches PLANE_CTL when the first new-format frame lands.
        enablePlanes(original.scan30);
        if (recovering) {
            port.write(XIFB_REG_VIDEO_DIP_CTL_A, dipCtlOrig);
        } else {
            xifbMtlWriteHdrSdp(port, mode.hdr, mode.hdrMeta, mode.bpc, mode.useVscSdp);
        }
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
        enablePlanes(original.scan30);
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
