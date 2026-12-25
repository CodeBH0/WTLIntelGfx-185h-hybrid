// xifb_edid.h: Pure C++17 EDID / DisplayID timing parser, override validation, and eDP DSC planning for XeGfxIntelFB.
// Kernel-independent so host unit tests run the exact same code against real panel EDIDs and override files.
#pragma once
#include <stdint.h>

static constexpr int XIFB_EDID_MAX = 512;
static constexpr int XIFB_MAX_EDID_MODES = 16;
static constexpr uint64_t XIFB_DP14_UNCOMP_BPS = 25920000000ull; // HBR3 x4 (8.1 Gbps * 4 * 8/10)
static constexpr uint32_t XIFB_TIMING_TAG = 0x4b350001u;

struct XifbTiming {
    uint64_t pixelClock;       // Hz
    uint32_t hActive, hBlanking, hSyncOffset, hSyncPulseWidth;
    uint32_t vActive, vBlanking, vSyncOffset, vSyncPulseWidth;
    uint8_t  hSyncPos, vSyncPos;
    uint8_t  preferred;
    bool requiresDsc;         // RGB 8 bpc exceeds the four-lane HBR3 payload
    uint16_t dscBppX16;        // Nonzero only after planning against the panel DPCD
    uint16_t dscSliceWidth;
    uint16_t dscSliceHeight;
    uint32_t refreshMHz;       // milli-Hz
    uint32_t refresh16;        // 16.16 fixed point Hz
};

static inline bool xifbFileTrusted(uint32_t uid, uint32_t mode)
{
    return uid == 0 && !(mode & 022u);
}

static inline bool xifbEdidValid(const uint8_t *e, uint32_t n)
{
    static const uint8_t hdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    if (!e || n < 128 || n > (uint32_t)XIFB_EDID_MAX || (n % 128) != 0) return false;
    for (unsigned i = 0; i < 8; i++) if (e[i] != hdr[i]) return false;
    if ((n / 128u) != (uint32_t)e[126] + 1u) return false;
    for (uint32_t b = 0; b < n; b += 128) {
        uint8_t sum = 0;
        for (uint32_t i = 0; i < 128; i++) sum = (uint8_t)(sum + e[b + i]);
        if (sum != 0) return false;
    }
    return true;
}

static inline bool xifbEdidSameDisplay(const uint8_t *a, const uint8_t *b)
{
    return a && b && a[8] == b[8] && a[9] == b[9] && a[10] == b[10] && a[11] == b[11];
}

// "<VVVV>-<PPPP>.bin": vendor = bytes 8..9 (big-endian), product = bytes 11,10 (stored little-endian).
static inline void xifbEdidOverrideName(const uint8_t *real, char *out, unsigned size)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!real || !out || size < 14) { if (out && size) out[0] = 0; return; }
    const uint8_t b[4] = { real[8], real[9], real[11], real[10] };
    unsigned k = 0;
    for (unsigned i = 0; i < 4; i++) {
        out[k++] = hex[b[i] >> 4];
        out[k++] = hex[b[i] & 0x0f];
        if (i == 1) out[k++] = '-';
    }
    out[k++] = '.'; out[k++] = 'b'; out[k++] = 'i'; out[k++] = 'n'; out[k] = 0;
}

static inline bool xifbEdidVerticalRange(const uint8_t *e, int len, uint32_t *minHz, uint32_t *maxHz)
{
    if (!e || len < 128 || !minHz || !maxHz) return false;
    for (int off = 54; off + 18 <= 126; off += 18) {
        const uint8_t *d = e + off;
        if (d[0] || d[1] || d[2] || d[3] != 0xfd) continue;
        uint32_t lo = d[5], hi = d[6];
        if (d[4] & 2u) hi += 255u;
        if (d[4] & 1u) lo += 255u;
        if (!lo || hi < lo) return false;
        *minHz = lo; *maxHz = hi;
        return true;
    }
    return false;
}

// EDID 1.4 byte 20 digital color bit depth (0 = undefined/analog, else 6/8/10/12/14/16 bpc).
static inline unsigned xifbEdidDigitalBpc(const uint8_t *e, int len)
{
    if (!e || len < 128 || !(e[20] & 0x80u)) return 0;
    static constexpr unsigned table[8] = { 0, 6, 8, 10, 12, 14, 16, 0 };
    return table[(e[20] >> 4) & 7u];
}

// CTA-861 HDR Static Metadata Data Block (extension block 0x02, tag 7, extended tag 6):
// bit 2 of EOTF mask is SMPTE ST 2084 (PQ / HDR10).
static inline bool xifbEdidHdrPq(const uint8_t *e, int len, unsigned *maxLumCode)
{
    if (!e || len < 256) return false;
    for (int blk = 128; blk + 128 <= len; blk += 128) {
        const uint8_t *x = e + blk;
        if (x[0] != 0x02) continue;
        const unsigned end = x[2] < 4 ? 4u : (x[2] > 127 ? 127u : (unsigned)x[2]);
        for (unsigned i = 4; i < end;) {
            const unsigned tag = x[i] >> 5, dlen = x[i] & 31u;
            if (i + 1u + dlen > end) break;
            if (tag == 7u && dlen >= 3u && x[i + 1] == 6u && (x[i + 2] & 4u)) {
                if (maxLumCode) *maxLumCode = dlen >= 5u ? x[i + 4] : 0u;
                return true;
            }
            i += 1u + dlen;
        }
    }
    return false;
}

// True when the eDP sink's DSC decoder and EDID both allow 10 bpc RGB input.
static inline bool xifbSinkSupports10Bpc(const uint8_t (&caps)[16], const uint8_t *e, int len)
{
    if (!(caps[0] & 1u) || !(caps[9] & 1u) || !(caps[10] & 4u)) return false;
    const unsigned ebpc = xifbEdidDigitalBpc(e, len);
    return ebpc == 0 || ebpc >= 10u;
}

static inline void xifbFinalizeTiming(XifbTiming *t)
{
    const uint64_t tot = (uint64_t)(t->hActive + t->hBlanking) * (uint64_t)(t->vActive + t->vBlanking);
    t->refreshMHz = tot ? (uint32_t)((t->pixelClock * 1000ull + tot / 2ull) / tot) : 0;
    t->refresh16  = tot ? (uint32_t)(((t->pixelClock << 16) + tot / 2ull) / tot) : 0;
    t->requiresDsc = t->pixelClock > XIFB_DP14_UNCOMP_BPS / 24u;
}

// Candidate DSC geometry for the Display 14 RGB 8 bpc path. Offsets are relative to DPCD 0x060.
static inline bool xifbPlanEdpDsc(XifbTiming &t, const uint8_t (&caps)[16])
{
    if (!t.requiresDsc || !(caps[0] & 1u) || !(caps[9] & 1u) || !(caps[10] & 2u) ||
        (caps[1] & 0xfu) != 1u || !(caps[1] >> 4) || !t.hActive || !t.vActive || t.vActive % 2u)
        return false;

    // eDP DSC 1.1 RGB baseline is 8 bpp. The receiver's limit is in 6.4 fixed point.
    constexpr uint16_t bppX16 = 8u * 16u;
    const uint32_t maxBppX16 = ((caps[8] & 3u) << 8) | caps[7];
    if (maxBppX16 < bppX16 || t.pixelClock > XIFB_DP14_UNCOMP_BPS / 8u) return false;

    // DPCD RGB throughput codes, in megapixels per second per slice.
    constexpr uint16_t throughput[] = {0, 340, 400, 450, 500, 550, 600, 650, 700, 750, 800, 850, 900, 950, 1000, 170};
    const uint64_t maxSliceClock = throughput[caps[11] & 0xfu] * 1000000ull;
    const uint32_t maxSliceWidth = caps[12] * 320u;
    constexpr uint8_t counts[] = {1, 2, 4};
    constexpr uint8_t countBits[] = {1u << 0, 1u << 1, 1u << 3};
    for (unsigned i = 0; i < sizeof counts; ++i) {
        const uint32_t count = counts[i];
        if (!(caps[4] & countBits[i]) || t.hActive % count ||
            t.hActive / count > maxSliceWidth || t.pixelClock > count * maxSliceClock)
            continue;
        // Follow i915's even divisor selection, starting at its preferred 108 lines.
        uint32_t height = 108;
        while (height <= t.vActive && t.vActive % height) height += 2;
        t.dscBppX16 = bppX16;
        t.dscSliceWidth = static_cast<uint16_t>(t.hActive / count);
        t.dscSliceHeight = static_cast<uint16_t>(height <= t.vActive ? height : 2);
        return true;
    }
    return false;
}

static inline bool xifbTimingSane(const XifbTiming &t)
{
    if (!t.pixelClock || t.hActive < 320 || t.vActive < 200) return false;
    if (t.hActive > 16384 || t.vActive > 16384) return false;
    if (!t.hBlanking || !t.vBlanking || !t.hSyncPulseWidth || !t.vSyncPulseWidth) return false;
    if (t.hSyncOffset + t.hSyncPulseWidth > t.hBlanking) return false;
    if (t.vSyncOffset + t.vSyncPulseWidth > t.vBlanking) return false;
    const uint32_t hz = (t.refreshMHz + 500u) / 1000u;
    if (hz < 23u || hz > 1000u) return false;
    return true;
}

static inline bool xifbTryAppendTiming(const XifbTiming &cand, uint32_t filterW, uint32_t filterH,
                                       XifbTiming *out, int *count, int cap)
{
    if (!out || !count || *count >= cap) return false;
    if (!xifbTimingSane(cand)) return false;
    if (filterW && filterH && (cand.hActive != filterW || cand.vActive != filterH)) return false;
    const uint32_t hz = (cand.refreshMHz + 500u) / 1000u;
    for (int i = 0; i < *count; i++) {
        if (out[i].hActive != cand.hActive || out[i].vActive != cand.vActive) continue;
        const uint32_t ohz = (out[i].refreshMHz + 500u) / 1000u;
        if (ohz + 1u >= hz && ohz <= hz + 1u) return false;
    }
    out[(*count)++] = cand;
    return true;
}

static inline bool xifbParseDtd(const uint8_t *d, bool preferred, XifbTiming *t)
{
    const uint64_t clk = (uint64_t)(d[0] | ((uint32_t)d[1] << 8)) * 10000ull;
    if (!clk) return false;
    if (d[17] & 0x80u) return false;   // skip interlaced
    *t = {};
    t->pixelClock = clk;
    t->hActive = d[2] | ((uint32_t)(d[4] & 0xf0u) << 4);
    t->hBlanking = d[3] | ((uint32_t)(d[4] & 0x0fu) << 8);
    t->vActive = d[5] | ((uint32_t)(d[7] & 0xf0u) << 4);
    t->vBlanking = d[6] | ((uint32_t)(d[7] & 0x0fu) << 8);
    t->hSyncOffset = d[8] | ((uint32_t)(d[11] & 0xc0u) << 2);
    t->hSyncPulseWidth = d[9] | ((uint32_t)(d[11] & 0x30u) << 4);
    t->vSyncOffset = (d[10] >> 4) | ((uint32_t)(d[11] & 0x0cu) << 2);
    t->vSyncPulseWidth = (d[10] & 0x0fu) | ((uint32_t)(d[11] & 0x03u) << 4);
    t->hSyncPos = (d[17] >> 1) & 1u;
    t->vSyncPos = (d[17] >> 2) & 1u;
    t->preferred = preferred ? 1u : 0u;
    xifbFinalizeTiming(t);
    return xifbTimingSane(*t);
}

// DisplayID Type I (tag 0x03, unit 10 kHz) and Type VII (tag 0x22, unit 1 kHz) detailed timing (20 bytes).
static inline bool xifbParseDisplayIdTiming(const uint8_t *q, uint64_t unitHz, XifbTiming *t)
{
    if (q[3] & 0x10u) return false;    // skip interlaced
    const uint32_t pclkRaw = (uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16);
    const uint32_t hsoRaw = (uint32_t)q[8] | ((uint32_t)q[9] << 8);
    const uint32_t vsoRaw = (uint32_t)q[16] | ((uint32_t)q[17] << 8);
    *t = {};
    t->pixelClock = ((uint64_t)pclkRaw + 1ull) * unitHz;
    t->hActive = ((uint32_t)q[4] | ((uint32_t)q[5] << 8)) + 1u;
    t->hBlanking = ((uint32_t)q[6] | ((uint32_t)q[7] << 8)) + 1u;
    t->hSyncOffset = (hsoRaw & 0x7fffu) + 1u;
    t->hSyncPos = (uint8_t)((hsoRaw >> 15) & 1u);
    t->hSyncPulseWidth = ((uint32_t)q[10] | ((uint32_t)q[11] << 8)) + 1u;
    t->vActive = ((uint32_t)q[12] | ((uint32_t)q[13] << 8)) + 1u;
    t->vBlanking = ((uint32_t)q[14] | ((uint32_t)q[15] << 8)) + 1u;
    t->vSyncOffset = (vsoRaw & 0x7fffu) + 1u;
    t->vSyncPos = (uint8_t)((vsoRaw >> 15) & 1u);
    t->vSyncPulseWidth = ((uint32_t)q[18] | ((uint32_t)q[19] << 8)) + 1u;
    t->preferred = (uint8_t)((q[3] >> 7) & 1u);
    xifbFinalizeTiming(t);
    return xifbTimingSane(*t);
}

// Parse all unique detailed timings from EDID base block, CEA-861 (0x02), and DisplayID (0x70) extensions.
// If filterW && filterH are non-zero, only timings matching that raster are returned.
static inline int xifbParseEdidTimings(const uint8_t *e, int len, uint32_t filterW, uint32_t filterH,
                                       XifbTiming *out, int cap)
{
    if (!e || len < 128 || !out || cap <= 0) return 0;
    int n = 0;
    for (int i = 0; i < 4; i++) {
        XifbTiming t;
        if (xifbParseDtd(e + 54 + 18 * i, i == 0, &t))
            xifbTryAppendTiming(t, filterW, filterH, out, &n, cap);
    }
    const int blocks = len / 128;
    for (int blk = 1; blk < blocks; blk++) {
        const uint8_t *b = e + blk * 128;
        if (b[0] == 0x02) {
            // CEA-861 extension block DTDs
            for (int o = b[2]; o >= 4 && o + 18 <= 127; o += 18) {
                XifbTiming t;
                if (xifbParseDtd(b + o, false, &t))
                    xifbTryAppendTiming(t, filterW, filterH, out, &n, cap);
            }
        } else if (b[0] == 0x70) {
            // DisplayID 1.x / 2.x extension block
            int end = 5 + (int)b[2];
            if (end > 127) end = 127;
            int p = 5;
            while (p + 3 <= end) {
                const uint8_t tag = b[p];
                const uint8_t blen = b[p + 2];
                if (tag == 0 && blen == 0) break;
                if (p + 3 + (int)blen > 127) break;
                if (tag == 0x03 || tag == 0x22) {
                    const uint64_t unit = (tag == 0x03) ? 10000ull : 1000ull;
                    for (int q = p + 3; q + 20 <= p + 3 + (int)blen; q += 20) {
                        XifbTiming t;
                        if (xifbParseDisplayIdTiming(b + q, unit, &t))
                            xifbTryAppendTiming(t, filterW, filterH, out, &n, cap);
                    }
                }
                p += 3 + (int)blen;
            }
        }
    }
    return n;
}

static inline uint32_t xifbSnapHzModes(const XifbTiming *modes, int n, uint32_t meas)
{
    if (!modes || n <= 0) return meas;
    uint32_t best = meas, bd = ~0u;
    for (int i = 0; i < n; i++) {
        const uint32_t hz = modes[i].refresh16;
        if (!hz) continue;
        const uint32_t d = hz > meas ? hz - meas : meas - hz;
        if (d < bd) { bd = d; best = hz; }
    }
    return (meas && bd > meas / 50u) ? meas : best;
}

static inline int xifbFindModeByHz(const XifbTiming *modes, int n, uint32_t targetHz16)
{
    if (!modes || n <= 0) return -1;
    if (!targetHz16) return 0;
    int best = -1;
    uint32_t bd = ~0u;
    for (int i = 0; i < n; i++) {
        const uint32_t hz = modes[i].refresh16;
        const uint32_t d = hz > targetHz16 ? hz - targetHz16 : targetHz16 - hz;
        if (d < bd) { bd = d; best = i; }
    }
    if (best >= 0 && bd <= (targetHz16 / 50u + 65536u)) return best;
    return 0;
}

static inline int xifbMatchTiming(const XifbTiming *modes, int n, uint32_t w, uint32_t h, uint32_t roundedHz)
{
    if (!modes || n <= 0 || !w || !h || !roundedHz) return -1;
    for (int i = 0; i < n; i++) {
        if (modes[i].hActive != w || modes[i].vActive != h) continue;
        const uint32_t mhz = (modes[i].refreshMHz + 500u) / 1000u;
        if (mhz + 1u >= roundedHz && mhz <= roundedHz + 1u) return i;
    }
    return -1;
}

static inline bool xifbPackNvrmTiming(const XifbTiming &m, uint32_t t[13])
{
    if (!xifbTimingSane(m) || m.pixelClock > 0xffffffffull) return false;
    t[0]  = XIFB_TIMING_TAG;
    t[1]  = (uint32_t)m.pixelClock;
    t[2]  = m.hActive;
    t[3]  = m.hActive + m.hSyncOffset;
    t[4]  = m.hActive + m.hSyncOffset + m.hSyncPulseWidth;
    t[5]  = m.hActive + m.hBlanking;
    t[6]  = m.vActive;
    t[7]  = m.vActive + m.vSyncOffset;
    t[8]  = m.vActive + m.vSyncOffset + m.vSyncPulseWidth;
    t[9]  = m.vActive + m.vBlanking;
    t[10] = m.refreshMHz;
    t[11] = m.hSyncPos;
    t[12] = m.vSyncPos;
    return true;
}
