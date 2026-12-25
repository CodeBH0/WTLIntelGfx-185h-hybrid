// <xeflip> Zero-copy scan-out on the Intel panel: a local addition to WTLIntelGfx v0.0.47-v0.0.48 (ThinkBook 14+ 155H, 7D55).
// Included by nvrm-accel.cpp inside its NMX_XEGFX block, after nvXeWaitVblank. The hardware half (plane checks, GGTT
// slots, PLANE_SURF and its latch) is xeflip_core.h, tested on the host by work/xeflip/test_xeflip.py.
//
// performTransaction tries nvXeFlip first for head 4 (the Intel panel). It answers true when the frame is on the panel
// (or kept back, as the copy path keeps frames whose pixels are not in memory yet) and false when the frame should be
// copied as before; the reason is in debug.xegfxaccel_xeflip_last_why. After a copied frame nvXeFlipHome shows the boot
// framebuffer again. When no frame came for nvaccel_xeflip_idle_ms the idle call copies the frame on screen into the
// boot framebuffer and shows that, so a WindowServer that stops (or exits) leaves its last picture, not a frozen slot.
// Off by default:  sudo sysctl -w debug.xegfxaccel_xeflip=1  (0 goes back to copying from the next frame).
static IOLock *gXfPollLock;
static int gXfPollEv;
static int gXfNsPerLine = 3000;   // auto-calibrated from PIPEDSL: ~2795 ns @165Hz, ~7700 ns @60Hz
static uint64_t gXfCalAbs;
static unsigned gXfCalLine;
static void xfSleepUs(unsigned us)
{
    if (!gXfPollLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXfPollLock)) IOLockFree(l);
    }
    if (!gXfPollLock) { IOSleep(1); return; }
    uint64_t dl = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &dl);
    IOLockLock(gXfPollLock);
    IOLockSleepDeadline(gXfPollLock, (event_t)&gXfPollEv, dl, THREAD_UNINT);
    IOLockUnlock(gXfPollLock);
}
static void xfWaitScanline(unsigned vact, unsigned line, unsigned n)
{
    const uint64_t now = mach_absolute_time();
    if (n == 0) {
        gXfCalAbs = now;
        gXfCalLine = line;
    } else if (line > gXfCalLine && line < vact && gXfCalLine < vact) {
        const unsigned dl = line - gXfCalLine;
        if (dl >= 20u) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - gXfCalAbs, &ns);
            if (ns >= 80000ull && ns <= 15000000ull) {
                const unsigned npl = (unsigned)(ns / dl);
                if (npl >= 1000u && npl <= 20000u) {
                    const int prev = __atomic_load_n(&gXfNsPerLine, __ATOMIC_RELAXED);
                    __atomic_store_n(&gXfNsPerLine, (prev * 3 + (int)npl) / 4, __ATOMIC_RELAXED);
                }
            }
            gXfCalAbs = now;
            gXfCalLine = line;
        }
    } else {
        gXfCalAbs = now;
        gXfCalLine = line;
    }
    if (vact < 240u || line >= vact) {
        IODelay(20);
        return;
    }
    const unsigned npl = (unsigned)__atomic_load_n(&gXfNsPerLine, __ATOMIC_RELAXED);
    const uint64_t remUs = ((uint64_t)(vact - line) * (uint64_t)npl) / 1000ull;
    if (remUs > 2200ull)      xfSleepUs(900);
    else if (remUs > 950ull)  xfSleepUs(250);
    else if (remUs > 450ull)  xfSleepUs(100);
    else                      IODelay(20);
}
#define XF_PAUSE(n) IOSleep(1)
#define XF_WAIT_LINE(vact, line, n) xfWaitScanline((vact), (line), (n))
#include "xeflip_core.h"

extern "C" {
void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);
}
static int gXeFlip = 0, gXeFlipAsync = 1, gXeFlipAsyncDepth = 2, gXeFlipFlush = 1, gXeFlipFlushWorkers = 1, gXfFlushUs = 0, gXeFlipIdleMs = 1000, gXfLastWhy = 0, gXfMapUs = 0, gXfFlipUs = 0, gXfLogs = 0;
// Per-stage frame timing: where a frame's time goes between two performTransaction calls. Off costs two clock reads
// per frame; on (default) the sysctls below tell whether the limit is WindowServer's composite or our own flip path.
static int gXfProf = 1;
static int gXfProfReadyUs = 0, gXfProfReadyMaxUs = 0;     // nvSurfWaitReady: waiting for the composite's GPU work
static int gXfProfQueueUs = 0, gXfProfQueueMaxUs = 0;     // performTransaction -> worker picks the frame up
static int gXfProfCycleUs = 0, gXfProfCycleMaxUs = 0;     // worker: one frame through nvXeFlipDo
static int gXfProfGapUs = 0, gXfProfGapMaxUs = 0;         // performTransaction -> next performTransaction
static int gXfProfCompUs = 0, gXfProfCompMaxUs = 0;       // previous latch -> next performTransaction (WindowServer compositing)
static uint64_t gXfProfLastSubmit;        // mach time of the previous performTransaction
static int gXfCopyGate = 1;              // 1 = ask the copy path about the surface before flipping (see xeflip_copy_gate)
// Publish only after CLWB and SFENCE. The previous frame's write-back time
// cannot bound how long this frame takes if the worker is preempted.
static int gXfFlushPos = 0;              // 0 = CLWB before arm, 1 = after arm, 2 = estimate by vblank (1/2 for A/B)
static int gXfProfCopyUs = 0, gXfProfCopyMaxUs = 0;   // nvAccelSurfCopyReady: surface not yet safe for the copy path
/* No early transaction interrupt here: signalling right after the arm instead of after the latch froze WindowServer
 * (flips/performTransaction stuck at 0, xeflip_last_why -7, unrecoverable at runtime). See docs/ui-perf-165hz.md 7. */
static int gXfFlushUnroll = 4;           // CLWB lines per iteration in the write-back loop (4 or 8)
static SInt64 gCntXfAsyncFlips, gCntXfAsyncDrops;
static struct xf gXf;
static xf_u64 gXfPte[XF_SLOTS][XF_SLOT_PAGES];
static IOMemoryDescriptor *gXfMd[XF_SLOTS];         // retained and prepared while its slot maps it
static IOMemoryMap *gXfMap[XF_SLOTS];               // persistent kernel mapping for CLWB write-back before scanout
static unsigned long long gXfGeo[XF_SLOTS][3];      // width, height, row pitch of the surface in each slot
static unsigned gXfFmt[XF_SLOTS];                   // pixel format ('BGRA' or 'l10r') of the surface in each slot
static IOLock *gXfLock;
static struct thread_call *gXfIdleCall;
static IOService *gXfFb;                            // framebuffer of the last flip (held by the accelerator)
static uint64_t gXfLastFlip;
static SInt64 gCntXfFlips, gCntXfL10rFlips, gCntXfMaps, gCntXfHomes, gCntXfIdleHomes, gCntXfKept, gCntXfCopied;
static char gXfGgtt[192] = "not placed yet (written when debug.xegfxaccel_xeflip goes to 1)";
static bool xfHomeWithCopy(NVAccel *a, bool requireCopy = true);
static bool xfRelease(int i);
static IOSurface *gXfSurface[XF_SLOTS];
static IOLock *xfLock(void);
static bool xfAsyncBusy(void);
// switching on (0 -> 1) places the slots again: scan the GGTT for ranges that hold only scratch (xf_place). Here, in
// the sysctl's thread, not in WindowServer's frame path: the scan reads about 700,000 entries once.
static bool xfPlaceNow(void)
{
    NVAccel *a = NVAccel::gAccel;
    if (!gXeMmio && a && a->fPCI) gXeMmio = a->fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!gXeMmio || gXeMmio->getLength() < 0x1000000) { snprintf(gXfGgtt, sizeof gXfGgtt, "no BAR0 mapping: not placed"); return false; }
    IOLock *l = xfLock(); if (!l) return false;
    IOLockLock(l);
    if (!xfHomeWithCopy(a)) {
        IOLockUnlock(l); snprintf(gXfGgtt, sizeof gXfGgtt, "a slot is on screen and the boot framebuffer did not come back: not placed"); return false;
    }
    for (int i = 0; i < XF_SLOTS; i++) if (!xfRelease(i)) {
        IOLockUnlock(l);
        return false;
    }
    gXf.bar = (volatile xf_u8 *)gXeMmio->getVirtualAddress(); gXf.pte = gXfPte;
    char map[XF_MAP_CHUNKS + 1]; int cand = 0, uni = 0;
    const uint64_t t0 = mach_absolute_time();
    const int n = xf_place(&gXf, map, &cand, &uni);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    snprintf(gXfGgtt, sizeof gXfGgtt, "%d slot(s) %08x %08x %08x %08x; scratch %llx; %d/%d ranges free; %llu ms; map %s",
             n, gXf.base[0], gXf.base[1], gXf.base[2], gXf.base[3], gXf.scratch, uni, cand, ns / 1000000ull, map);
    IOLockUnlock(l);
    ALOG("xeflip: GGTT scan: %s", gXfGgtt);
    gXfLogs = 0;
    return n > 0;
}
static int nvxeflip_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gXeFlip;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    if (v && !gXeFlip && !xfPlaceNow()) return EBUSY;
    gXeFlip = v ? 1 : 0;
    return 0;
}
ACCEL_SYSCTL(PROC, ACCEL_OID(xeflip), CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, NULL, 0,
            nvxeflip_sysctl, "I", "1 = the Intel panel scans WindowServer's composited surface directly (no copy; "
            "places the slots first); 0 = copy every frame (default)");
ACCEL_SYSCTL(STRING, ACCEL_OID(xeflip_ggtt), CTLFLAG_RD | CTLFLAG_LOCKED, gXfGgtt, sizeof gXfGgtt,
              "the last slot placement: slots, scratch entry, uniform ranges, a map of the GGTT in 64 MiB ('.' scratch, "
              "'~' stale data, no real entry; '#' real entries; 's' slot)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_idle_ms), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXeFlipIdleMs, 0,
           "no frame for this long: copy the frame on screen into the boot framebuffer and show that (min 100)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_last_why), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfLastWhy, 0,
           "why the last frame was copied: -1 no pipe, -2 plane format, -3 pitch, -4 no slot, -5 slot range in use, -6 too big, "
           "-7 no latch, -8 no BAR0, -9 pixel format, -10 geometry, -11 surface memory");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_map_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfMapUs, 0, "last surface mapped into a slot, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flip_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfFlipUs, 0, "last flip until the panel took it, us");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_flips), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfFlips, "frames shown straight from the surface (zero copy)");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_l10r_flips), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfL10rFlips, "10-bit l10r frames shown straight from the surface (zero copy)");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_maps), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfMaps, "surfaces mapped into a GGTT slot");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_homes), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfHomes, "boot framebuffer shown again after a copied frame");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_idle_homes), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfIdleHomes, "boot framebuffer shown again after an idle panel (frame copied first)");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_kept), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfKept, "frames kept back while the surface or display plane was busy");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_copied), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfCopied, "frames handed to the copy path (see last_why)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_async), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXeFlipAsync, 0, "1 = run xeflip wait+latch on a worker thread_call (non-blocking performTransaction); 0 = synchronous");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_async_depth), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXeFlipAsyncDepth, 0, "xeflip async FIFO queue depth behind active flip (1..2)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flush), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXeFlipFlush, 0, "1 = CLWB write-back surface cache lines to DRAM before PLANE_SURF flip (MTL LLC->DE coherency)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flush_workers), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXeFlipFlushWorkers, 0, "parallel workers for xeflip CLWB write-back (1..4)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flush_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfFlushUs, 0, "last xeflip CLWB write-back duration, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_prof), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProf, 0, "1 = measure the per-frame stages below (two clock reads per frame)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_ready_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfReadyUs, 0, "last nvSurfWaitReady (waiting for the composited surface's GPU work), us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_ready_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfReadyMaxUs, 0, "max nvSurfWaitReady seen, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_queue_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfQueueUs, 0, "last performTransaction -> async worker start, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_queue_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfQueueMaxUs, 0, "max performTransaction -> async worker start, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_cycle_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCycleUs, 0, "last async worker pass through one frame (ready+flush+latch), us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_cycle_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCycleMaxUs, 0, "max async worker pass, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_gap_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfGapUs, 0, "last performTransaction -> next performTransaction (the real frame period), us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_gap_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfGapMaxUs, 0, "max performTransaction period seen, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_comp_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCompUs, 0, "last latch -> next performTransaction (WindowServer compositing side), us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_comp_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCompMaxUs, 0, "max latch -> next performTransaction seen, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_copy_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCopyUs, 0, "last nvAccelSurfCopyReady (copy-path pageoff gate, may take the family lock), us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_copy_max_us), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfProfCopyMaxUs, 0, "max nvAccelSurfCopyReady seen, us");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_copy_gate), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfCopyGate, 0, "1 = ask the copy path about the surface before flipping (family lock, up to 8 x 1 ms sleeps); 0 = trust the GPU-ready wait");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flush_unroll), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfFlushUnroll, 0, "CLWB cache lines per iteration in the xeflip write-back (4 or 8): more lines in flight per core");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_flush_pos), CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfFlushPos, 0, "0 = CLWB before the PLANE_SURF arm, 1 = arm first then CLWB, 2 = auto by distance to the next vblank (default)");
ACCEL_SYSCTL(INT, ACCEL_OID(xeflip_ns_per_line), CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &gXfNsPerLine, 0, "auto-calibrated scanline duration for xeflip VBlank wait, ns");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_async_flips), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfAsyncFlips, "xeflip frames completed asynchronously");
ACCEL_SYSCTL(QUAD, ACCEL_OID(xeflip_async_drops), CTLFLAG_RD | CTLFLAG_LOCKED, &gCntXfAsyncDrops, "queued xeflip frames superseded by a newer frame");

static void nvXeFlipSysctls(void)
{
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip)));          sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_idle_ms)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_last_why))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_map_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flip_us)));  sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flips)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_l10r_flips)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_maps)));     sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_homes)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_idle_homes))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_kept)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_copied)));   sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_ggtt)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_async)));    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_async_depth)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_async_flips)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_async_drops)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flush)));    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flush_workers)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flush_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_ns_per_line)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_prof)));     sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_ready_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_queue_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_cycle_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_gap_us)));   sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_comp_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_ready_max_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_queue_max_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_cycle_max_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_gap_max_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_comp_max_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_copy_us)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_copy_max_us))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_copy_gate)));
    sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flush_pos))); sysctl_register_oid(&ACCEL_SYSCTL_SYMBOL(ACCEL_OID(xeflip_flush_unroll)));
}

static bool xfNo(int why)
{
    gXfLastWhy = why; OSAddAtomic64(1, &gCntXfCopied);
    if (gXfLogs < 16) { gXfLogs++; ALOG("xeflip: frame copied instead (reason %d, see debug.xegfxaccel_xeflip_last_why)", why); }
    return false;
}
static IOLock *xfLock(void)
{
    if (!gXfLock) { IOLock *l = IOLockAlloc(); if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXfLock)) IOLockFree(l); }
    return gXfLock;
}
// lock held. Both the IOSurface identity and the prepared pages outlive scanout.
static bool xfRelease(int i)
{
    if (gXfMd[i] && !xf_retire(&gXf, i)) return false;
    if (gXfMap[i]) { gXfMap[i]->release(); gXfMap[i] = nullptr; }
    if (gXfMd[i]) { gXfMd[i]->complete(); gXfMd[i]->release(); gXfMd[i] = nullptr; }
    if (gXfSurface[i]) { ((OSObject *)gXfSurface[i])->release(); gXfSurface[i] = nullptr; }
    gXfFmt[i] = 0;
    gXf.s[i].key = 0;
    return true;
}
// Write back dirty LLC cache lines to DRAM before the Display Engine scans out via GGTT PAT 2 (UC).
// Uses 4x-unrolled CLWB (66 0F AE /6, Meteor Lake 185H) + SFENCE, work-stolen across up to 4 cores.
static constexpr unsigned kXfFlushMaxHelpers = 3;
static constexpr size_t kXfFlushChunkBytes = 512u * 1024u;
static struct thread_call *gXfFlushCall[kXfFlushMaxHelpers];
static uintptr_t gXfFlushBase, gXfFlushEnd;
static uint32_t gXfFlushChunks, gXfFlushGen;
static volatile uint32_t gXfFlushActiveGen, gXfFlushCursor;
static volatile int32_t gXfFlushInFlight;

static inline void xfClwbRange(uintptr_t a, uintptr_t e)
{
    if (gXfFlushUnroll >= 8) {
        while (a + 512 <= e) {
            __asm__ __volatile__(
                ".byte 0x66, 0x0f, 0xae, 0x30\n\t"
                ".byte 0x66, 0x0f, 0xae, 0x70, 0x40\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0x80, 0x00, 0x00, 0x00\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0xc0, 0x00, 0x00, 0x00\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0x00, 0x01, 0x00, 0x00\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0x40, 0x01, 0x00, 0x00\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0x80, 0x01, 0x00, 0x00\n\t"
                ".byte 0x66, 0x0f, 0xae, 0xb0, 0xc0, 0x01, 0x00, 0x00\n\t"
                :: "a"(a) : "memory");
            a += 512;
        }
    }
    while (a + 256 <= e) {
        __asm__ __volatile__(
            ".byte 0x66, 0x0f, 0xae, 0x30\n\t"
            ".byte 0x66, 0x0f, 0xae, 0x70, 0x40\n\t"
            ".byte 0x66, 0x0f, 0xae, 0xb0, 0x80, 0x00, 0x00, 0x00\n\t"
            ".byte 0x66, 0x0f, 0xae, 0xb0, 0xc0, 0x00, 0x00, 0x00\n\t"
            :: "a"(a) : "memory");
        a += 256;
    }
    for (; a < e; a += 64)
        __asm__ __volatile__(".byte 0x66, 0x0f, 0xae, 0x30" :: "a"(a) : "memory");
}

static void xfFlushDrainChunks(void)
{
    const uintptr_t base = gXfFlushBase, end = gXfFlushEnd;
    const uint32_t total = gXfFlushChunks;
    for (;;) {
        const uint32_t idx = __atomic_fetch_add(&gXfFlushCursor, 1u, __ATOMIC_ACQ_REL);
        if (idx >= total) break;
        const uintptr_t s = base + (uintptr_t)idx * kXfFlushChunkBytes;
        uintptr_t e = s + kXfFlushChunkBytes;
        if (e > end) e = end;
        xfClwbRange(s, e);
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

static void xfFlushWorker(void *, void *)
{
    if (__atomic_load_n(&gXfFlushActiveGen, __ATOMIC_ACQUIRE) == 0u) return;
    __atomic_fetch_add(&gXfFlushInFlight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gXfFlushActiveGen, __ATOMIC_SEQ_CST) != 0u)
        xfFlushDrainChunks();
    __atomic_fetch_sub(&gXfFlushInFlight, 1, __ATOMIC_RELEASE);
}

static void xfFlushSlot(int i, unsigned long long bytes)
{
    if (!gXeFlipFlush || i < 0 || i >= XF_SLOTS || !gXfMap[i]) return;
    const uintptr_t base = (uintptr_t)gXfMap[i]->getVirtualAddress();
    const size_t len = (size_t)gXfMap[i]->getLength();
    if (!base || len < bytes) return;
    const uint64_t t0 = mach_absolute_time();
    const uintptr_t a = base & ~63ul;
    const uintptr_t e = base + (size_t)bytes;
    int workers = gXeFlipFlushWorkers;
    if (workers < 1) workers = 1;
    if (workers > (int)(kXfFlushMaxHelpers + 1)) workers = (int)(kXfFlushMaxHelpers + 1);
    if (workers > 1 && bytes >= (2ull * kXfFlushChunkBytes)) {
        const uint32_t nHelpers = (uint32_t)(workers - 1);
        const uint32_t chunks = (uint32_t)(((e - a) + kXfFlushChunkBytes - 1u) / kXfFlushChunkBytes);
        gXfFlushBase = a;
        gXfFlushEnd = e;
        gXfFlushChunks = chunks;
        __atomic_store_n(&gXfFlushCursor, 0u, __ATOMIC_RELAXED);
        const uint32_t gen = (++gXfFlushGen) | 1u;
        __atomic_store_n(&gXfFlushActiveGen, gen, __ATOMIC_SEQ_CST);
        for (uint32_t k = 0; k < nHelpers; k++) {
            if (!gXfFlushCall[k]) gXfFlushCall[k] = thread_call_allocate(xfFlushWorker, (void *)(uintptr_t)k);
            if (gXfFlushCall[k]) thread_call_enter(gXfFlushCall[k]);
        }
        xfFlushDrainChunks();
        __atomic_store_n(&gXfFlushActiveGen, 0u, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&gXfFlushInFlight, __ATOMIC_SEQ_CST) != 0)
            __asm__ __volatile__("pause" ::: "memory");
        __asm__ __volatile__("sfence" ::: "memory");
    } else {
        xfClwbRange(a, e);
        __asm__ __volatile__("sfence" ::: "memory");
    }
    gXfFlushUs = (int)nvXeUs(t0);
}
// Lock held. Use the existing mapping, and publish the boot surface only after the copy is visible.
static bool xfCopyFrontToBoot(NVAccel *a, bool *boot30Out = nullptr)
{
    const int i = xf_slot_of(&gXf, gXf.front);
    if (!a || !gXfFb || i < 0 || !gXfMap[i] || !gXfSurface[i]) return false;
    unsigned before, after;
    const unsigned id = gXfSurface[i]->getSurfaceID();
    if (!nvSurfSnapshot(id, &before) ||
        (xf_rd(gXf.bar, XF_PLANE_SURF(gXf.pipe)) & ~0xfffu) != gXf.front ||
        (xf_rd(gXf.bar, XF_PLANE_SURFLIVE(gXf.pipe)) & ~0xfffu) != gXf.front) return false;
    const auto *src = (const unsigned char *)gXfMap[i]->getVirtualAddress();
    const unsigned long long w = gXfGeo[i][0], h = gXfGeo[i][1], p = gXfGeo[i][2];
    const unsigned fmt = gXfFmt[i] ? gXfFmt[i] : XE_IOP_FMT_BGRA;
    struct NVRMVramRequest q = {};
    q.version = NVRM_VRAM_ABI_VERSION;
    if (!src || gXfMap[i]->getLength() < h * p ||
        a->askFramebufferForScanout(&q, gXfFb) != kIOReturnSuccess ||
        !q.kva || q.width != w || q.height != h || q.pitch < 4 * w)
        return false;
    const bool dst30 = (q.flags & NVRM_VRAM_SCANOUT_30BIT) != 0;
    if (boot30Out) *boot30Out = dst30;
    auto *dst = (unsigned char *)q.kva;
    if (XE_IOP_IS_DIRECT_MATCH(fmt, dst30)) {
        for (unsigned long long y = 0; y < h; y++)
            memcpy(dst + y * q.pitch, src + y * p, (size_t)(4 * w));
    } else {
        for (unsigned long long y = 0; y < h; y++)
            xe_iop_convert_row((volatile unsigned *)(dst + y * q.pitch),
                               (const volatile unsigned *)(src + y * p),
                               (unsigned)w, fmt, dst30 ? 1 : 0);
    }
    __asm__ __volatile__("sfence" ::: "memory");
    return nvSurfSnapshot(id, &after) && before == after &&
        (xf_rd(gXf.bar, XF_PLANE_SURF(gXf.pipe)) & ~0xfffu) == gXf.front &&
        (xf_rd(gXf.bar, XF_PLANE_SURFLIVE(gXf.pipe)) & ~0xfffu) == gXf.front;
}

static bool xfHomeWithCopy(NVAccel *a, bool requireCopy)
{
    if (gXf.pend) return false;
    if (!gXf.bar || !gXf.boot || gXf.front == gXf.boot) return true;
    bool boot30 = gXf.boot_fmt30 != 0;
    if (!xfCopyFrontToBoot(a, &boot30) && requireCopy) return false;
    if (!requireCopy && a && gXfFb) {
        struct NVRMVramRequest q = {};
        q.version = NVRM_VRAM_ABI_VERSION;
        if (a->askFramebufferForScanout(&q, gXfFb) == kIOReturnSuccess)
            boot30 = (q.flags & NVRM_VRAM_SCANOUT_30BIT) != 0;
    }
    return xf_home_fmt(&gXf, boot30 ? 1 : 0) != 0;
}

static void xfScheduleIdle(unsigned ms)
{
    uint64_t dl = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &dl);
    thread_call_enter_delayed(gXfIdleCall, dl);
}

static void xfIdle(void *, void *)
{
    constexpr unsigned keepMappingsMs = 5000;
    IOLock *l = gXfLock;
    if (!l) return;
    IOLockLock(l);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - gXfLastFlip, &ns);
    const unsigned idleMs = gXeFlipIdleMs < 100 ? 100u : (unsigned)gXeFlipIdleMs;
    if (gXf.pend || xfAsyncBusy()) {
        xfScheduleIdle(idleMs);
    } else if (gXf.boot && ns + 2000000ull >= (uint64_t)idleMs * 1000000ull) {
        if (gXf.front != gXf.boot && xfHomeWithCopy(NVAccel::gAccel, true))
            OSAddAtomic64(1, &gCntXfIdleHomes);
        if (gXf.front == gXf.boot) {
            // The window switch after a short idle commonly uses these same surfaces.
            const unsigned releaseMs = idleMs + keepMappingsMs;
            const uint64_t elapsedMs = ns / 1000000ull;
            if (elapsedMs >= releaseMs) {
                for (int i = 0; i < XF_SLOTS; i++) if (!xfRelease(i)) xfScheduleIdle(idleMs);
            } else {
                xfScheduleIdle((unsigned)(releaseMs - elapsedMs));
            }
        } else xfScheduleIdle(idleMs);
    }
    IOLockUnlock(l);
}
static void xfArmIdle(void)
{
    if (!gXfIdleCall) gXfIdleCall = thread_call_allocate(xfIdle, nullptr);
    if (!gXfIdleCall) return;
    xfScheduleIdle(gXeFlipIdleMs < 100 ? 100u : (unsigned)gXeFlipIdleMs);
}

// Synchronous core: wait for GPU completion, map the surface into a GGTT slot, write PLANE_SURF and wait for the latch.
// The first mapping of a surface (getPhysicalSegment + map, measured at 7 ms) and the latch wait (0.7-4.3 ms per frame)
// run outside gXf's lock: the lock now only guards the slot table and the PLANE_SURF write, so a slow map or a slow
// latch no longer serializes every other frame of the same engine behind it.
/* rough time left until the next vblank starts, us; -1 when the pipe does not report a sane scanline */
static int xf_vblank_left_us(struct xf *x)
{
    const xf_u32 vtotal = (xf_rd(x->bar, XF_VTOTAL(x->pipe)) & 0xffffu) + 1u;
    const xf_u32 line = xf_rd(x->bar, XF_PIPEDSL(x->pipe)) & 0xfffffu;
    const unsigned npl = (unsigned)__atomic_load_n(&gXfNsPerLine, __ATOMIC_RELAXED);
    if (!vtotal || vtotal < 16u || line > vtotal || !npl) return -1;
    return (int)(((uint64_t)(vtotal - line) * npl) / 1000u);
}

static bool nvXeFlipDo(NVAccel *a, IOService *fb, unsigned head, IOSurface *s, volatile xf_u8 *bar, int p, void *pipe)
{
    const unsigned fmt = s->getPixelFormat();
    const bool raw10 = (fmt == XE_IOP_FMT_L10R);
    if (!raw10 && fmt != XE_IOP_FMT_BGRA) return xfNo(-9);
    const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!H || !P || P > XF_SLOT_STRIDE / H) return xfNo(XF_TOO_BIG);
    const unsigned long long bytes = H * P;
    if (!md || md->getLength() < bytes) return xfNo(-11);
    // as the copy path: the composite must be finished, and its newest pixels in the surface's memory
    const uint64_t tReady0 = mach_absolute_time();
    if (!nvSurfWaitReady(s->getSurfaceID())) { OSAddAtomic64(1, &gCntXfKept); return true; }
    if (gXfProf) {
        const int r = (int)nvXeUs(tReady0);
        gXfProfReadyUs = r;
        if (r > gXfProfReadyMaxUs) gXfProfReadyMaxUs = r;
    }
    unsigned writeSeq, checkSeq;
    const unsigned sid = s->getSurfaceID();
    if (!nvSurfSnapshot(sid, &writeSeq)) { OSAddAtomic64(1, &gCntXfKept); return true; }
    bool copyOk = true;
    if (gXfCopyGate) {
        const uint64_t tCopy0 = mach_absolute_time();
        copyOk = nvAccelSurfCopyReady(s, head);
        if (gXfProf) {
            const int v = (int)nvXeUs(tCopy0);
            gXfProfCopyUs = v;
            if (v > gXfProfCopyMaxUs) gXfProfCopyMaxUs = v;
        }
    }
    if (!copyOk) { OSAddAtomic64(1, &gCntXfKept); return true; }
    IOLock *l = xfLock();
    if (!l) return xfNo(-8);
    const xf_u64 key = (xf_u64)(uintptr_t)md;
    IOLockLock(l);
    if (!gXeFlip || gXf.pend) {
        IOLockUnlock(l);
        OSAddAtomic64(1, &gCntXfKept);
        return true;
    }
    int i = xf_lookup(&gXf, key);
    if (i < 0) {
        IOLockUnlock(l);
        const xf_u32 pages = (xf_u32)((bytes + 4095) >> 12);
        if (pages > XF_SLOT_PAGES) return xfNo(XF_TOO_BIG);
        // gather the surface's pages and the kernel mapping without the lock: the first flip of a surface costs tens of
        // ms here, and the copy path used to keep the engine's frames queued behind that while holding gXf.
        if (md->prepare() != kIOReturnSuccess) return xfNo(-11);
        const size_t physSize = pages * sizeof(xf_u64);
        auto *phys = (xf_u64 *)IOMalloc(physSize);
        if (!phys) { md->complete(); return xfNo(-11); }
        const uint64_t t0 = mach_absolute_time();
        bool whole = true;
        for (xf_u32 k = 0; k < pages && whole; k++) {
            IOByteCount len = 0;
            const addr64_t pa = md->getPhysicalSegment((IOByteCount)k << 12, &len, kIOMemoryMapperNone);
            const xf_u64 left = bytes - ((xf_u64)k << 12);
            if (!pa || (pa & ~XF_PTE_ADDR) || len < (left < 4096 ? left : 4096)) whole = false;
            else phys[k] = pa;
        }
        IOMemoryMap *m = whole ? md->map(kIOMapReadOnly) : nullptr;
        if (!m) { IOFree(phys, physSize); md->complete(); return xfNo(-11); }
        IOLockLock(l);
        if (gXf.pend || !gXeFlip) {
            IOLockUnlock(l);
            IOFree(phys, physSize); m->release(); md->complete();
            OSAddAtomic64(1, &gCntXfKept);
            return true;
        }
        i = xf_lookup(&gXf, key);
        if (i < 0) {
            gXf.bar = bar; gXf.pte = gXfPte; gXf.pipe = p;
            i = xf_pick(&gXf);
            if (i >= 0) {
                if (!xfRelease(i) || xf_map(&gXf, i, key, phys, pages) != XF_OK) i = -1;
            }
            IOFree(phys, physSize);
            if (i >= 0) {
                ((OSObject *)s)->retain(); gXfSurface[i] = s;
                md->retain(); gXfMd[i] = md; gXfMap[i] = m;
                gXfGeo[i][0] = W; gXfGeo[i][1] = H; gXfGeo[i][2] = P;
                gXfFmt[i] = fmt;
                gXfMapUs = (int)nvXeUs(t0);
            } else {
                IOLockUnlock(l);
                m->release(); md->complete();
                return xfNo(XF_NO_SLOT);
            }
            const SInt64 nm = OSAddAtomic64(1, &gCntXfMaps);
            if (nm < 8) ALOG("xeflip: surface 0x%x %llux%llu pitch %llu%s -> slot %d at GGTT 0x%08x (%u pages, %d us)",
                             s->getSurfaceID(), W, H, P, raw10 ? " l10r" : "", i, xf_slot_addr(&gXf, i), pages, gXfMapUs);
        } else {
            IOFree(phys, physSize);
            m->release(); md->complete();
        }
    }
    if (!gXfSurface[i] || gXfSurface[i]->getSurfaceID() != s->getSurfaceID() || gXfFmt[i] != fmt ||
        gXfGeo[i][0] != W || gXfGeo[i][1] != H || gXfGeo[i][2] != P) {
        IOLockUnlock(l);
        return xfNo(-11);
    }
    // No slot can be released between lookup/mapping and the hardware arm.
    gXf.bar = bar; gXf.pte = gXfPte; gXf.pipe = p;
    const uint64_t t1 = mach_absolute_time();
    // Arm first when we can: the panel only picks the surface up at the next vblank, so the write-back can hide in
    // that window. If vblank is already too close for the flush to finish first, keep the safe order.
    int flushAfter = (gXfFlushPos == 1);
    if (gXfFlushPos == 2) {
        const int left = xf_vblank_left_us(&gXf);
        const int need = gXfFlushUs + 1500;   // measured flush + margin for a shared core
        flushAfter = (left < 0) ? 0 : (left > need);
    }
    if (!flushAfter) xfFlushSlot(i, bytes);
    if (!nvSurfSnapshot(sid, &checkSeq) || checkSeq != writeSeq) {
        IOLockUnlock(l);
        OSAddAtomic64(1, &gCntXfKept);
        return true;
    }
    const int armed = xf_arm_fmt(&gXf, i, raw10 ? 1 : 0);
    if (flushAfter) xfFlushSlot(i, bytes);
    if (armed < 0) {
        IOLockUnlock(l);
        return xfNo(armed);
    }
    if (armed == 0) {
        const xf_u32 want = gXf.pend, f0 = gXf.pendF0;
        IOLockUnlock(l);
        const bool latched = xf_confirm(&gXf, want, f0) != 0;
        IOLockLock(l);
        gXf.pend = 0;
        if (!latched) {
            const xf_u32 previous = gXf.front ? gXf.front : gXf.boot;
            const int prevFmt30 = gXf.front ? (int)gXf.front_fmt30 : (int)gXf.boot_fmt30;
            (void)xf_show_fmt(&gXf, previous, prevFmt30);
            gXf.front = xf_rd(gXf.bar, XF_PLANE_SURFLIVE(gXf.pipe)) & ~0xfffu;
            IOLockUnlock(l);
            return xfNo(XF_NO_LATCH);
        }
        gXf.front = want;
        gXf.front_fmt30 = raw10 ? 1 : 0;
        gXf.s[i].lru = ++gXf.tick;
    }
    gXfFlipUs = (int)nvXeUs(t1);
    gXfFb = fb; gXfLastFlip = mach_absolute_time();
    const SInt64 n = OSAddAtomic64(1, &gCntXfFlips);
    if (raw10) OSAddAtomic64(1, &gCntXfL10rFlips);
    if (n < 3 || n == 600) ALOG("xeflip: frame #%lld on the panel straight from surface 0x%x%s (slot %d, %d us to latch, boot 0x%08x)",
                                (long long)n + 1, s->getSurfaceID(), raw10 ? " l10r" : "", i, gXfFlipUs, gXf.boot);
    xfArmIdle();
    IOLockUnlock(l);
    return true;
}

// Pipelined async xeflip worker: keeps WindowServer's performTransaction non-blocking while wait+latch run off-thread.
struct XeFlipQueued {
    IOSurface *s;
    void *pipe;
    void *txn;
    IOService *fb;
    int p;
    uint64_t enq;               // mach time of the performTransaction that queued it
};
struct XeFlipAsync {
    IOLock *lock;
    struct thread_call *call;
    volatile SInt32 busy;
    void *pipe;
    NVAccel *a;
    IOService *fb;
    unsigned head;
    volatile xf_u8 *bar;
    int p;
    IOSurface *curS;
    void *curTxn;
    uint64_t curEnq;
    XeFlipQueued q[2];
    unsigned qHead;
    unsigned qCount;
};
static XeFlipAsync gXfAs;
static bool xfAsyncBusy(void)
{
    return __atomic_load_n(&gXfAs.busy, __ATOMIC_ACQUIRE) != 0;
}

static IOLock *xfAsLock(void)
{
    if (!gXfAs.lock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gXfAs.lock)) IOLockFree(l);
    }
    return gXfAs.lock;
}
static bool nvXeFlipTxnInFlight(const void *pipe, const void *txn)
{
    if (!__atomic_load_n(&gXfAs.busy, __ATOMIC_ACQUIRE) || !pipe) return false;
    IOLock *l = gXfAs.lock;
    if (!l) return false;
    IOLockLock(l);
    bool inFlight = false;
    if (gXfAs.busy) {
        inFlight = gXfAs.pipe == pipe && gXfAs.curS && (!txn || gXfAs.curTxn == txn);
        for (unsigned k = 0; !inFlight && k < gXfAs.qCount; k++) {
            const XeFlipQueued &e = gXfAs.q[(gXfAs.qHead + k) & 1u];
            inFlight = e.pipe == pipe && (!txn || e.txn == txn);
        }
    }
    IOLockUnlock(l);
    return inFlight;
}
static void xfAsyncRun(void *, void *)
{
    IOLock *l = xfAsLock();
    if (!l) return;
    for (;;) {
        IOLockLock(l);
        IOSurface *s = gXfAs.curS;
        NVAccel *a = gXfAs.a;
        IOService *fb = gXfAs.fb;
        const unsigned head = gXfAs.head;
        volatile xf_u8 *bar = gXfAs.bar;
        const int p = gXfAs.p;
        void *pipe = gXfAs.pipe;
        const uint64_t enq = gXfAs.curEnq;
        IOLockUnlock(l);

        if (s && a && fb && bar && gXeFlip) {
            if (gXfProf) {
                if (enq) {
                    const int q = (int)nvXeUs(enq);
                    gXfProfQueueUs = q;
                    if (q > gXfProfQueueMaxUs) gXfProfQueueMaxUs = q;
                }
                const uint64_t t0 = mach_absolute_time();
                nvXeFlipDo(a, fb, head, s, bar, p, pipe);
                const int cyc = (int)nvXeUs(t0);
                gXfProfCycleUs = cyc;
                if (cyc > gXfProfCycleMaxUs) gXfProfCycleMaxUs = cyc;
            } else {
                nvXeFlipDo(a, fb, head, s, bar, p, pipe);
            }
            OSAddAtomic64(1, &gCntXfAsyncFlips);
        }
        if (s) ((OSObject *)s)->release();

        IOLockLock(l);
        gXfAs.curS = nullptr;
        gXfAs.curTxn = nullptr;
        gXfAs.curEnq = 0;
        bool hasNext = false;
        if (gXfAs.qCount > 0) {
            XeFlipQueued &e = gXfAs.q[gXfAs.qHead];
            gXfAs.pipe = e.pipe; e.pipe = nullptr; gXfAs.curS = e.s; gXfAs.curTxn = e.txn; gXfAs.fb = e.fb; gXfAs.p = e.p; gXfAs.curEnq = e.enq;
            e.s = nullptr; e.txn = nullptr; e.fb = nullptr; e.p = 0; e.enq = 0;
            gXfAs.qHead = (gXfAs.qHead + 1u) & 1u;
            gXfAs.qCount--;
            hasNext = true;
        } else {
            __atomic_store_n(&gXfAs.busy, 0, __ATOMIC_RELEASE);
            IOLockWakeup(l, (event_t)&gXfAs.busy, false);
        }
        IOLockUnlock(l);

        if (pipe) {
            _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(pipe, nullptr);
            ((NVDisplayPipe *)pipe)->release();
        }
        if (!hasNext) break;
    }
}

// true: the frame is on the panel (or queued asynchronously / kept back); false: copy it as before
static bool nvXeFlip(NVAccel *a, IOService *fb, unsigned head, IOSurface *s, void *pipe, void *txn)
{
    if (!gXeFlip || head != 4 || !s || !a) return false;
    if (!gXeMmio && a->fPCI) gXeMmio = a->fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!gXeMmio || gXeMmio->getLength() < 0x1000000) return xfNo(-8);
    const unsigned fmt = s->getPixelFormat();
    if (fmt != XE_IOP_FMT_BGRA && fmt != XE_IOP_FMT_L10R) return xfNo(-9);   // native Display 14 XRGB8888 or XRGB2101010 ('l10r')
    const unsigned long long W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    if (!W || !H || W > 16384 || H > 16384 || P < 4 * W || (P & 63)) return xfNo(-10);
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!H || !P || P > XF_SLOT_STRIDE / H) return xfNo(XF_TOO_BIG);
    const unsigned long long bytes = H * P;
    if (!md || md->getLength() < bytes) return xfNo(-11);
    volatile xf_u8 *bar = (volatile xf_u8 *)gXeMmio->getVirtualAddress();
    const int p = xf_pipe_find(bar, (xf_u32)W, (xf_u32)H, (xf_u32)P);
    if (p < 0) return xfNo(p);

    // frame period as WindowServer sees it: performTransaction-to-performTransaction, and the part of it that is
    // WindowServer's own compositing (previous latch -> this submit). Together with the worker's cycle above these
    // add up to the frame period, so a missed VBlank can be blamed on the right stage.
    uint64_t now = 0;
    if (gXfProf) {
        now = mach_absolute_time();
        if (gXfProfLastSubmit) {
            const int g = (int)nvXeUs(gXfProfLastSubmit);
            gXfProfGapUs = g;
            if (g > gXfProfGapMaxUs) gXfProfGapMaxUs = g;
        }
        if (gXfLastFlip) {
            const int c = (int)nvXeUs(gXfLastFlip);
            gXfProfCompUs = c;
            if (c > gXfProfCompMaxUs) gXfProfCompMaxUs = c;
        }
        gXfProfLastSubmit = now;
    }

    if (gXeFlipAsync && pipe) {
        IOLock *l = xfAsLock();
        if (l) {
            IOLockLock(l);
            if (!gXfAs.call) gXfAs.call = thread_call_allocate(xfAsyncRun, nullptr);
            if (!gXeFlip || (gXfAs.busy && (gXfAs.a != a || gXfAs.head != head || gXfAs.bar != bar))) {
                IOLockUnlock(l);
                return false;
            }
            if (gXfAs.call) {
                ((NVDisplayPipe *)pipe)->retain();
                XeFlipQueued dropped[2];
                unsigned ndrop = 0;
                ((OSObject *)s)->retain();
                bool kick = false;
                const unsigned cap = (gXeFlipAsyncDepth <= 1) ? 1u : 2u;
                if (!__atomic_load_n(&gXfAs.busy, __ATOMIC_ACQUIRE)) {
                    gXfAs.pipe = pipe; gXfAs.a = a; gXfAs.fb = fb; gXfAs.head = head;
                    gXfAs.bar = bar; gXfAs.p = p;
                    gXfAs.curS = s; gXfAs.curTxn = txn; gXfAs.curEnq = now;
                    gXfAs.qHead = 0; gXfAs.qCount = 0;
                    __atomic_store_n(&gXfAs.busy, 1, __ATOMIC_RELEASE);
                    kick = true;
                } else {
                    while (gXfAs.qCount >= cap) {
                        XeFlipQueued &old = gXfAs.q[gXfAs.qHead];
                        dropped[ndrop++] = old; old.pipe = nullptr;
                        old.s = nullptr; old.txn = nullptr; old.fb = nullptr;
                        gXfAs.qHead = (gXfAs.qHead + 1u) & 1u;
                        gXfAs.qCount--;
                    }
                    XeFlipQueued &dst = gXfAs.q[(gXfAs.qHead + gXfAs.qCount) & 1u];
                    dst.s = s; dst.pipe = pipe; dst.txn = txn; dst.fb = fb; dst.p = p; dst.enq = now;
                    gXfAs.qCount++;
                }
                IOLockUnlock(l);
                for (unsigned j = 0; j < ndrop; ++j) {
                    void *droppedPipe = dropped[j].pipe;
                    ((OSObject *)dropped[j].s)->release();
                    OSAddAtomic64(1, &gCntXfAsyncDrops);
                    _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(droppedPipe, nullptr);
                    ((NVDisplayPipe *)droppedPipe)->release();
                }
                if (kick) thread_call_enter(gXfAs.call);
                return true;
            }
            IOLockUnlock(l);
        }
    }
    return nvXeFlipDo(a, fb, head, s, bar, p, pipe);
}
// after a copied frame (it went into the boot framebuffer): show the boot framebuffer again and sync PLANE_CTL format
static void nvXeFlipHome(NVAccel *a, unsigned w, unsigned h, unsigned pitch, bool boot30 = false)
{
    IOLock *l = xfLock();
    if (!l) return;
    IOLockLock(l);
    if (gXf.bar && gXf.boot) {
        const xf_u32 wantFmt = boot30 ? XF_PLANE_FMT_XRGB2101010 : XF_PLANE_FMT_XRGB8888;
        const xf_u32 curFmt = xf_rd(gXf.bar, XF_PLANE_CTL(gXf.pipe)) & (XF_PLANE_FMT_MASK | XF_PLANE_ORDER_RGBX);
        if ((gXf.front != gXf.boot || curFmt != wantFmt) && xf_home_fmt(&gXf, boot30 ? 1 : 0))
            OSAddAtomic64(1, &gCntXfHomes);
    } else if (a && a->fPCI) {
        // Early boot copy path (before xeflip is enabled): sync PLANE_CTL format after pixels land in boot FB.
        if (!gXeMmio) gXeMmio = a->fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
        if (gXeMmio && gXeMmio->getLength() >= 0x80000) {
            volatile xf_u8 *bar = (volatile xf_u8 *)gXeMmio->getVirtualAddress();
            const int p = xf_pipe_find(bar, w, h, pitch);
            if (p >= 0) (void)xf_sync_plane_fmt(bar, p, boot30 ? 1 : 0);
        }
    }
    IOLockUnlock(l);
}
// the accelerator stops: last frame into the boot framebuffer, boot framebuffer on the panel, surfaces let go
static void nvXeFlipShutdown(void)
{
    gXeFlip = 0;
    if (IOLock *al = gXfAs.lock) {
        uint64_t dl = 0; clock_interval_to_deadline(250, kMillisecondScale, &dl);
        IOLockLock(al);
        while (__atomic_load_n(&gXfAs.busy, __ATOMIC_ACQUIRE) && mach_absolute_time() < dl)
            IOLockSleepDeadline(al, (event_t)&gXfAs.busy, dl, THREAD_UNINT);
        IOLockUnlock(al);
    }
    IOLock *l = gXfLock;
    if (!l) return;
    IOLockLock(l);
    if (xfHomeWithCopy(NVAccel::gAccel, false)) { for (int i = 0; i < XF_SLOTS; i++) xfRelease(i); }
    IOLockUnlock(l);
}
#define XEFLIP_TRY(a, fb, head, s, pipe, txn) nvXeFlip((a), (fb), (head), (s), (pipe), (txn))
// </xeflip>
