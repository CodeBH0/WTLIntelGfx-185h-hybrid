/*
 * Pixel conversion for the Intel Xe display pipe's copy path (XeGfxAccel).
 * Plain C, no kernel headers, no FPU/SSE/AVX instructions (safe for -mkernel builds),
 * so host unit tests compile and verify the exact same code.
 *
 * macOS 26 composites 10-bit desktops, the login window and the lock screen into 'l10r':
 * ARGB2101010 in one little-endian 32-bit word (alpha 31-30, red 29-20, green 19-10, blue 9-0).
 * Unlike NVKMS (X2B10G10R10), Intel Display 14 natively scans XRGB2101010 (PLANE_CTL_FORMAT_XRGB_2101010,
 * ORDER_RGBX=0), which matches macOS 'l10r' bit-for-bit with zero R/B swap.
 *
 * 30-bit scanout (dst30 == 1): X2R10G10B10 (alpha 31-30, red 29-20, green 19-10, blue 9-0).
 * 8-bit  scanout (dst30 == 0): X8R8G8B8    (alpha 31-24, red 23-16, green 15-8,  blue 7-0).
 */
#ifndef XE_IOP_PIXEL_H
#define XE_IOP_PIXEL_H

#define XE_IOP_FMT_BGRA 0x42475241u   /* 'BGRA': X8R8G8B8 LE */
#define XE_IOP_FMT_L10R 0x6c313072u   /* 'l10r': A2R10G10B10 LE */
#define XE_IOP_FMT_RGHA 0x52476841u   /* 'RGhA': four IEEE-754 half floats, R,G,B,A */

static inline unsigned xe_iop_l10r_to_x8r8g8b8(unsigned v)
{
    return 0xff000000u | ((v >> 6) & 0x00ff0000u) | ((v >> 4) & 0x0000ff00u) | ((v >> 2) & 0x000000ffu);
}

static inline unsigned xe_iop_bgra_to_x2r10g10b10(unsigned v)
{
    const unsigned b = v & 0xffu, g = (v >> 8) & 0xffu, r = (v >> 16) & 0xffu;
    return 0xC0000000u | (((r << 2) | (r >> 6)) << 20) | (((g << 2) | (g >> 6)) << 10) | ((b << 2) | (b >> 6));
}

/* IEEE 754 binary16 -> [0, 1023], clamped to [0, 1]. Pure integer math, no FPU. */
static inline unsigned xe_iop_half_to_unorm10(unsigned short h)
{
    if (h & 0x8000u) return 0u;
    const unsigned exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    if (exp == 31u) return man ? 0u : 1023u;
    if (exp >= 15u) return 1023u;
    if (exp == 0u) return 0u;
    const unsigned sh = 25u - exp;
    if (sh > 24u) return 0u;
    const unsigned v = (((1024u | man) * 1023u) + (1u << (sh - 1u))) >> sh;
    return v > 1023u ? 1023u : v;
}

static inline unsigned xe_iop_unorm10_to_8(unsigned c) { return (c * 255u + 511u) / 1023u; }

/* 4-byte-aligned 64-bit integer pixel pair (safe for -mkernel without FPU/SIMD register state). */
typedef unsigned long long xe_iop_u64_a4 __attribute__((aligned(4)));

static inline void xe_iop_rows_l10r_x8(volatile unsigned *dp, const volatile unsigned *sp, unsigned px)
{
    volatile xe_iop_u64_a4 *d = (volatile xe_iop_u64_a4 *)dp;
    const volatile xe_iop_u64_a4 *s = (const volatile xe_iop_u64_a4 *)sp;
    unsigned n = px >> 1, i;
    for (i = 0; i < n; i++) {
        const unsigned long long p = s[i];
        d[i] = 0xff000000ff000000ull
             | ((p >> 6) & 0x00ff000000ff0000ull)
             | ((p >> 4) & 0x0000ff000000ff00ull)
             | ((p >> 2) & 0x000000ff000000ffull);
    }
    if (px & 1u) dp[px - 1] = xe_iop_l10r_to_x8r8g8b8(sp[px - 1]);
}

static inline void xe_iop_rows_bgra_x2r10(volatile unsigned *dp, const volatile unsigned *sp, unsigned px)
{
    volatile xe_iop_u64_a4 *d = (volatile xe_iop_u64_a4 *)dp;
    const volatile xe_iop_u64_a4 *s = (const volatile xe_iop_u64_a4 *)sp;
    unsigned n = px >> 1, i;
    for (i = 0; i < n; i++) {
        const unsigned long long p = s[i];
        const unsigned long long b0 = p & 0x000000ff000000ffull;
        const unsigned long long g0 = (p >> 8) & 0x000000ff000000ffull;
        const unsigned long long r0 = (p >> 16) & 0x000000ff000000ffull;
        const unsigned long long b = (b0 << 2) | ((b0 >> 6) & 0x0000000300000003ull);
        const unsigned long long g = (g0 << 2) | ((g0 >> 6) & 0x0000000300000003ull);
        const unsigned long long r = (r0 << 2) | ((r0 >> 6) & 0x0000000300000003ull);
        d[i] = 0xC0000000C0000000ull | (r << 20) | (g << 10) | b;
    }
    if (px & 1u) dp[px - 1] = xe_iop_bgra_to_x2r10g10b10(sp[px - 1]);
}

static inline void xe_iop_rows_copy32(volatile unsigned *dp, const volatile unsigned *sp, unsigned px)
{
    volatile xe_iop_u64_a4 *d = (volatile xe_iop_u64_a4 *)dp;
    const volatile xe_iop_u64_a4 *s = (const volatile xe_iop_u64_a4 *)sp;
    unsigned n = px >> 1, i;
    for (i = 0; i < n; i++) d[i] = s[i];
    if (px & 1u) dp[px - 1] = sp[px - 1];
}

/*
 * Convert one row of pixels into the Intel scanout:
 *   dst30 == 1 -> X2R10G10B10 ('l10r' native Display 14 layout)
 *   dst30 == 0 -> X8R8G8B8    ('BGRA' native Display 14 layout)
 * Returns 0 on success, -1 for an unsupported source format.
 */
static inline int xe_iop_convert_row(volatile unsigned *dp, const volatile unsigned *sp,
                                     unsigned px, unsigned srcFmt, int dst30)
{
    unsigned i;
    if (srcFmt == XE_IOP_FMT_BGRA) {
        if (dst30) xe_iop_rows_bgra_x2r10(dp, sp, px);
        else       xe_iop_rows_copy32(dp, sp, px);
    } else if (srcFmt == XE_IOP_FMT_L10R) {
        if (dst30) xe_iop_rows_copy32(dp, sp, px);
        else       xe_iop_rows_l10r_x8(dp, sp, px);
    } else if (srcFmt == XE_IOP_FMT_RGHA) {
        const volatile unsigned short *h = (const volatile unsigned short *)sp;
        for (i = 0; i < px; i++) {
            const unsigned r = xe_iop_half_to_unorm10(h[i * 4 + 0]);
            const unsigned g = xe_iop_half_to_unorm10(h[i * 4 + 1]);
            const unsigned b = xe_iop_half_to_unorm10(h[i * 4 + 2]);
            dp[i] = dst30 ? (0xC0000000u | (r << 20) | (g << 10) | b)
                          : (0xff000000u | (xe_iop_unorm10_to_8(r) << 16) | (xe_iop_unorm10_to_8(g) << 8) | xe_iop_unorm10_to_8(b));
        }
    } else {
        return -1;
    }
    return 0;
}

#define XE_IOP_BYTES_PER_PIXEL(fmt) ((fmt) == XE_IOP_FMT_RGHA ? 8u : 4u)
#define XE_IOP_IS_DIRECT_MATCH(fmt, dst30) \
    (((fmt) == XE_IOP_FMT_BGRA && !(dst30)) || ((fmt) == XE_IOP_FMT_L10R && (dst30)))

#endif
