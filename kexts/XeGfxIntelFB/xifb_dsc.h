// SPDX-License-Identifier: MIT
// DSC equations and register packing based on DRM drm_dsc_helper.c and i915 intel_vdsc.c.
// Copyright (c) 2018 Intel Corporation
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
#pragma once

#include "xifb_edid.h"

// The sink receives one 128-byte PPS for the whole picture. Each Display 14
// VDSC engine receives its own picture width and number of slices per line.
struct XifbDscProgram {
    uint8_t sinkPps[128];
    uint32_t enginePps[19]; // hardware slots 0–10 and 16–18
    uint32_t thresholds[4];
    uint32_t ranges[8];
    uint8_t engineCount;
};

static inline uint32_t xifbDscCeilDiv(uint32_t dividend, uint32_t divisor)
{
    return (dividend + divisor - 1u) / divisor;
}

static inline void xifbDscPutBe16(uint8_t *bytes, uint32_t value)
{
    bytes[0] = static_cast<uint8_t>(value >> 8);
    bytes[1] = static_cast<uint8_t>(value);
}

// Supported profile: DSC 1.1 RGB, 8-bit or 10-bit input, 8-bit compressed output, one pipe.
static inline bool xifbBuildDscProgramForGeometry(uint32_t hActive, uint32_t vActive,
                                                  uint16_t sliceWidth, uint16_t sliceHeight,
                                                  uint16_t bppX16, const uint8_t (&caps)[16],
                                                  uint8_t bpc, XifbDscProgram &out)
{
    if (bpc != 8 && bpc != 10) return false;
    const uint8_t depthBit = (bpc == 10) ? 4u : 2u;
    if (bppX16 != 128 || caps[1] != 0x11 ||
        !(caps[0] & 1u) || !(caps[9] & 1u) || !(caps[10] & depthBit) ||
        sliceWidth < 3 || sliceHeight < 2 || hActive > 16384 || vActive > 16384 ||
        !hActive || !vActive || hActive % sliceWidth || vActive % sliceHeight)
        return false;

    const uint32_t sliceCount = hActive / sliceWidth;
    const uint32_t sliceRows = vActive / sliceHeight;
    const uint32_t lineDepthCode = caps[5] & 0xfu;
    if ((sliceCount != 1 && sliceCount != 2 && sliceCount != 4) ||
        sliceRows > 0xfffu || lineDepthCode > 8u)
        return false;

    const uint32_t lineDepth = lineDepthCode == 8 ? 8 : lineDepthCode + 9;
    // DSC 1.1 PPS has four bits for line buffer depth; depth 16 is a 1.2 feature.
    if (lineDepth > 13) return false;
    const bool blockPred = (caps[6] & 1u) != 0;

    constexpr uint32_t bitsPerPixel = 8;
    const uint32_t bitsPerComponent = bpc;
    constexpr uint32_t rcModelSize = 8192;
    constexpr uint32_t initialOffset = 6144;
    constexpr uint32_t xmitDelay = 512;
    constexpr uint32_t firstLineOffset = 12;
    constexpr uint32_t edgeFactor = 6;
    constexpr uint32_t targetOffset = 3;
    const uint32_t quantLimit = (bpc == 10) ? 15u : 11u;
    const uint32_t minFlatnessQp = (bpc == 10) ? 7u : 3u;
    const uint32_t maxFlatnessQp = (bpc == 10) ? 16u : 12u;
    constexpr uint32_t muxWordBits = 48; // 48 bits for both 8 bpc and 10 bpc (DSC 1.1)
    constexpr uint32_t bpgFraction = 1u << 11;

    const uint32_t groupsPerLine = xifbDscCeilDiv(sliceWidth, 3);
    const uint32_t chunkBytes = sliceWidth; // One byte per pixel for 8 bpp compressed output.
    const uint32_t sliceBits = 8u * chunkBytes * sliceHeight;
    const uint32_t maxExtraMuxBits = 3u * (muxWordBits + 4u * bitsPerComponent + 2u);
    if (sliceBits <= maxExtraMuxBits) return false;
    const uint32_t extraMuxBits = maxExtraMuxBits - (muxWordBits - sliceBits % muxWordBits + maxExtraMuxBits) % muxWordBits;
    const uint32_t initialScale = groupsPerLine < 24u ? 8u + groupsPerLine : 32u;
    const uint32_t scaleDecInterval = groupsPerLine / (initialScale - 8u);
    const uint32_t finalOffset = rcModelSize - xmitDelay * bitsPerPixel + extraMuxBits;
    const uint32_t finalScale = rcModelSize * 8u / (rcModelSize - finalOffset);
    const uint32_t nflOffset = xifbDscCeilDiv(firstLineOffset * bpgFraction, sliceHeight - 1u);
    const uint32_t sliceOffset = xifbDscCeilDiv((rcModelSize - initialOffset + extraMuxBits) * bpgFraction,
                                               groupsPerLine * sliceHeight);
    const uint32_t scaleIncInterval = finalScale > 9 ? finalOffset * bpgFraction /
        ((nflOffset + sliceOffset) * (finalScale - 9u)) : 0;
    const uint32_t minBufferBits = rcModelSize - initialOffset + xmitDelay * bitsPerPixel + groupsPerLine * firstLineOffset;
    const uint32_t decDelay = xifbDscCeilDiv(minBufferBits, bitsPerPixel) - xmitDelay;
    if (scaleDecInterval > 0xfffu || scaleIncInterval > 0xffffu ||
        nflOffset > 0xffffu || sliceOffset > 0xffffu || decDelay > 0xffffu)
        return false;

    out = {};
    out.engineCount = sliceCount == 1 ? 1 : 2;
    const uint32_t engineWidth = hActive / out.engineCount;
    const uint32_t engineSlices = sliceCount / out.engineCount;
    out.enginePps[0] = 0x11u | bitsPerComponent << 8 | lineDepth << 12 |
        (blockPred ? 1u << 16 : 0) | 1u << 17;
    out.enginePps[1] = bppX16;
    out.enginePps[2] = engineWidth << 16 | vActive;
    out.enginePps[3] = static_cast<uint32_t>(sliceWidth) << 16 | sliceHeight;
    out.enginePps[4] = decDelay << 16 | xmitDelay;
    out.enginePps[5] = scaleDecInterval << 16 | scaleIncInterval;
    out.enginePps[6] = maxFlatnessQp << 24 | minFlatnessQp << 16 | firstLineOffset << 8 | initialScale;
    out.enginePps[7] = nflOffset << 16 | sliceOffset;
    out.enginePps[8] = initialOffset << 16 | finalOffset;
    out.enginePps[9] = edgeFactor << 16 | rcModelSize;
    out.enginePps[10] = targetOffset << 20 | targetOffset << 16 | quantLimit << 8 | quantLimit;
    out.enginePps[16] = sliceRows << 20 | engineSlices << 16 | chunkBytes;
    out.enginePps[17] = 0;
    out.enginePps[18] = 0;

    uint8_t *pps = out.sinkPps;
    pps[0] = 0x11;
    pps[3] = static_cast<uint8_t>(bitsPerComponent << 4 | lineDepth);
    pps[4] = static_cast<uint8_t>((blockPred ? 0x20u : 0) | 0x10u);
    pps[5] = static_cast<uint8_t>(bppX16);
    xifbDscPutBe16(pps + 6, vActive);
    xifbDscPutBe16(pps + 8, hActive);
    xifbDscPutBe16(pps + 10, sliceHeight);
    xifbDscPutBe16(pps + 12, sliceWidth);
    xifbDscPutBe16(pps + 14, chunkBytes);
    xifbDscPutBe16(pps + 16, xmitDelay);
    xifbDscPutBe16(pps + 18, decDelay);
    pps[21] = static_cast<uint8_t>(initialScale);
    xifbDscPutBe16(pps + 22, scaleIncInterval);
    xifbDscPutBe16(pps + 24, scaleDecInterval);
    pps[27] = firstLineOffset;
    xifbDscPutBe16(pps + 28, nflOffset);
    xifbDscPutBe16(pps + 30, sliceOffset);
    xifbDscPutBe16(pps + 32, initialOffset);
    xifbDscPutBe16(pps + 34, finalOffset);
    pps[36] = static_cast<uint8_t>(minFlatnessQp);
    pps[37] = static_cast<uint8_t>(maxFlatnessQp);
    xifbDscPutBe16(pps + 38, rcModelSize);
    pps[40] = edgeFactor;
    pps[41] = static_cast<uint8_t>(quantLimit);
    pps[42] = static_cast<uint8_t>(quantLimit);
    pps[43] = targetOffset << 4 | targetOffset;

    // DSC 1.1 pre-SCR rate-control recommendations (VESA DSC 1.1 Table E-5 / Linux drm_dsc_helper.c).
    constexpr uint8_t thresholds[] = {14, 28, 42, 56, 70, 84, 98, 105, 112, 119, 121, 123, 125, 126};
    struct RcRange { uint8_t minQp, maxQp; int8_t bpgOffset; };
    static constexpr RcRange ranges8[15] = {
        {0, 4, 2}, {0, 4, 0}, {1, 5, 0}, {1, 6, -2}, {3, 7, -4},
        {3, 7, -6}, {3, 7, -8}, {3, 8, -8}, {3, 9, -8}, {3, 10, -10},
        {5, 11, -10}, {5, 12, -12}, {5, 13, -12}, {7, 13, -12}, {13, 15, -12}
    };
    static constexpr RcRange ranges10[15] = {
        {0, 4, 2}, {4, 8, 0}, {5, 9, 0}, {5, 10, -2}, {7, 11, -4},
        {7, 11, -6}, {7, 11, -8}, {7, 12, -8}, {7, 13, -8}, {7, 14, -10},
        {9, 15, -10}, {9, 16, -12}, {9, 17, -12}, {11, 17, -12}, {17, 19, -12}
    };
    const RcRange *ranges = (bpc == 10) ? ranges10 : ranges8;
    for (unsigned i = 0; i < sizeof thresholds; ++i) {
        pps[44 + i] = thresholds[i];
        out.thresholds[i / 4] |= static_cast<uint32_t>(thresholds[i]) << (8u * (i % 4));
    }
    for (unsigned i = 0; i < 15u; ++i) {
        const auto &range = ranges[i];
        const uint32_t bpg = static_cast<uint8_t>(range.bpgOffset) & 0x3fu;
        xifbDscPutBe16(pps + 58 + 2u * i, (range.minQp << 11) | (range.maxQp << 6) | bpg);
        const uint32_t hwRange = (bpg << 10) | (range.maxQp << 5) | range.minQp;
        out.ranges[i / 2] |= hwRange << (16u * (i % 2));
    }
    return true;
}

static inline bool xifbBuildDscProgram(const XifbTiming &timing, const uint8_t (&caps)[16], XifbDscProgram &out,
                                       uint8_t bpc = 8)
{
    if (!timing.requiresDsc) return false;
    return xifbBuildDscProgramForGeometry(timing.hActive, timing.vActive,
                                          timing.dscSliceWidth, timing.dscSliceHeight,
                                          timing.dscBppX16, caps, bpc, out);
}
