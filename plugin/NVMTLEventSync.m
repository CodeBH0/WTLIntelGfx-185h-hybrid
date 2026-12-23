/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "nvmtl_schedule_policy.h"

@interface NVMTLQueueReservation : NSObject { @public __weak NVMTLCommandBuffer *buffer; } @end
@implementation NVMTLQueueReservation @end
@interface NVMTLSubmissionPart : NSObject {
@public
    nvk_cmdbuf commands;
    NSSet *resources, *surfaces;
    NSArray *scratch;
    id waitEvent, signalEvent;
    uint64_t value;
    unsigned encoders;
    NSArray *signals;
    nvmtl_inflight *inflight;
    int aheadFailed;
    BOOL waitFolded;
    BOOL aheadEmpty;
    BOOL claimed;
    BOOL aheadSubmitting;
    NSArray<NVMTLBuffer *> *copyInputs;
    NSArray<NVMTLBuffer *> *hostReserved;
    NSSet<NVMTLBuffer *> *hostWritten;
    BOOL copyInputsPrepared, hasHostCopies, hostInflightMarked;
}
@end
static _Atomic unsigned gsub_inflight;
static _Atomic unsigned long long gsub_ahead, gsub_peak;
static NSMutableArray *nvmtl_quarantined_parts;
// Reserve the entire set before uploading. Keep the reservation through
// CPU writeback so a later submit cannot overwrite either side of this copy.
static os_unfair_lock nvmtl_host_reserve_lock = OS_UNFAIR_LOCK_INIT;
static BOOL nvmtl_part_host_enter(NVMTLSubmissionPart *part) {
    if (!part->hasHostCopies || part->hostInflightMarked) return YES;
    os_unfair_lock_lock(&nvmtl_host_reserve_lock);
    for (NVMTLBuffer *b in part->copyInputs) {
        if (!b->_hostPtr || b->_hostImmutable) continue;
        if (!nvmtl_host_range_prot_ok(b->_hostPtr, b->_hostLen, 0)) {
            b->_hostImmutable = 1;
            static _Atomic unsigned warned;
            if (atomic_fetch_add(&warned, 1) < 8)
                nvlog("part_host_enter: host range %p (%zu B) unmapped/unreadable; keeping snapshot", b->_hostPtr, b->_hostLen);
            continue;
        }
        if (b->_hostReadOnly) {
            if (b->_inflightHostWrite) {
                os_unfair_lock_unlock(&nvmtl_host_reserve_lock);
                return NO;
            }
            if (b->_inflightHost > 0 && b->_b.map && b->_hostLen && memcmp(b->_b.map, b->_hostPtr, b->_hostLen) != 0) {
                os_unfair_lock_unlock(&nvmtl_host_reserve_lock);
                return NO;
            }
        } else if (b->_inflightHost > 0 || b->_inflightHostWrite) {
            os_unfair_lock_unlock(&nvmtl_host_reserve_lock);
            return NO;
        }
    }
    NSMutableArray<NVMTLBuffer *> *reserved = nil;
    for (NVMTLBuffer *b in part->copyInputs) {
        if (!b->_hostPtr || b->_hostImmutable) continue;
        if (b->_hostReadOnly) {
            /* When _inflightHost > 0 the pre-check loop above already confirmed bytes match _b.map. */
            if (!b->_inflightHost && b->_b.map && b->_hostLen && memcmp(b->_b.map, b->_hostPtr, b->_hostLen) != 0) {
                const uint64_t t0 = nvmtl_perf_now();
                memcpy(b->_b.map, b->_hostPtr, b->_hostLen);
                nvmtl_perf_note(NVP_SYNCIN, t0, b->_hostLen);
            }
            b->_inflightHost++;
        } else {
            b->_inflightHostWrite = 1;
        }
        if (!reserved) reserved = [NSMutableArray new];
        [reserved addObject:b];
    }
    part->hostReserved = reserved;
    part->hostInflightMarked = YES;
    os_unfair_lock_unlock(&nvmtl_host_reserve_lock);
    return YES;
}
static void nvmtl_part_host_leave(NVMTLSubmissionPart *part) {
    if (!part->hostInflightMarked) return;
    os_unfair_lock_lock(&nvmtl_host_reserve_lock);
    for (NVMTLBuffer *b in part->hostReserved) {
        if (b->_hostReadOnly) {
            if (b->_inflightHost) b->_inflightHost--;
        } else {
            b->_inflightHostWrite = 0;
        }
    }
    part->hostReserved = nil;
    part->hostInflightMarked = NO;
    os_unfair_lock_unlock(&nvmtl_host_reserve_lock);
}
static int nvmtl_gsub_finish(NVMTLSubmissionPart *part) {
    nvmtl_inflight *const f = part->inflight;
    part->inflight = NULL;
    const int r = nvmtl_vk_submit_finish(f);
    atomic_fetch_sub(&gsub_inflight, 1);
    if (r == 0) nvmtl_vk_inflight_free(f);
    return r;
}
@interface NVMTLPendingSurfaceWrite : NSObject {
@public __weak NVMTLCommandBuffer *buffer; __weak NVMTLTexture *texture; uint32_t seed;
}
@end
@implementation NVMTLPendingSurfaceWrite @end
// Queue keys and command-buffer references are weak. An abandoned recording is
// never registered; completion removes committed entries without retaining VRAM.
static NSMapTable *nvmtl_surface_writers;
static _Atomic int g_pending_surf_writers;
static _Atomic uint64_t g_pending_surf_bloom;
static inline uint64_t nvmtl_surf_bloom_bits(uint64_t k) {
    const uint64_t h1 = (k * 0x9e3779b97f4a7c15ull) >> 58;
    const uint64_t h2 = ((k ^ (k >> 17)) * 0xbf58476d1ce4e5b9ull) >> 58;
    return (1ull << h1) | (1ull << h2);
}
// surface id and plane in one tagged NSNumber: no allocation on the per-bind path (it was a formatted string)
static id nvmtl_surface_writer_key(NVMTLTexture *t) {
    return @(((unsigned long long)IOSurfaceGetID(t->_surf) << 8) | ((unsigned long long)t->_plane & 0xff));
}
static BOOL nvmtl_surface_pending_write(NVMTLCommandBuffer *cb, NVMTLTexture *t) {
    if (!cb || !t || !t->_surf) return NO;
    const uint64_t bloom = atomic_load_explicit(&g_pending_surf_bloom, memory_order_acquire);
    if (__builtin_expect(!bloom, 1)) return NO;
    const uint64_t rk = ((uint64_t)IOSurfaceGetID(t->_surf) << 8) | ((uint64_t)t->_plane & 0xff);
    const uint64_t bits = nvmtl_surf_bloom_bits(rk);
    if (__builtin_expect((bloom & bits) != bits, 1)) return NO;
    @synchronized ([NVMTLCommandBuffer class]) {
        id key = @(rk);
        for (id queue in nvmtl_surface_writers.keyEnumerator) {
            NSDictionary *writes = [nvmtl_surface_writers objectForKey:queue];
            NVMTLPendingSurfaceWrite *write = writes[key];
            NVMTLCommandBuffer *writer = write ? write->buffer : nil;
            NVMTLTexture *backing = write ? write->texture : nil;
            const BOOL sameBacking = backing && (backing == t || (backing->_vramOn && t->_vramOn));
            if (writer && writer != cb && sameBacking && write->seed == IOSurfaceGetSeed(t->_surf)) return YES;
        }
        return NO;
    }
}
static void nvmtl_surface_register_writes(NVMTLCommandBuffer *cb) {
    // The same lock as pending_write and finish_writes, taken here too: the map is shared with the completion thread, and
    // its one caller holding this (recursive) lock today must not be what keeps WindowServer's heap intact.
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_surface_writers) nvmtl_surface_writers = [NSMapTable weakToStrongObjectsMapTable];
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        uint64_t addBloom = 0;
        for (NVMTLSubmissionPart *part in cb->_parts) for (NVMTLTexture *t in part->surfaces) {
            if (!t->_surf) continue;
            if (!writes) { writes = [NSMutableDictionary new]; [nvmtl_surface_writers setObject:writes forKey:cb->_queue]; }
            NVMTLPendingSurfaceWrite *write = [NVMTLPendingSurfaceWrite new];
            write->buffer = cb; write->texture = t; write->seed = IOSurfaceGetSeed(t->_surf);
            const uint64_t rk = ((uint64_t)IOSurfaceGetID(t->_surf) << 8) | ((uint64_t)t->_plane & 0xff);
            writes[@(rk)] = write;
            addBloom |= nvmtl_surf_bloom_bits(rk);
        }
        if (addBloom) {
            atomic_fetch_or_explicit(&g_pending_surf_bloom, addBloom, memory_order_release);
            atomic_store_explicit(&g_pending_surf_writers, 1, memory_order_release);
        }
    }
}
// WindowServer frame completion, with NVAccel's nvSurfGpuEscape: each surface a WindowServer command buffer renders is
// marked pending when it commits and ready when the GPU has finished it, and the swap waits for that in the kernel, off
// WindowServer's thread (NVIDIA completes flips on the display's flip event, never in the compositor). The marks go
// through NVK's surface escape because WindowServer's sandbox denies sysctl writes. A mark the kernel does not take (an
// older NVAccel, debug.nvaccel_surface_gpu_on=0) keeps WindowServer's own wait; that answer is re-read every second.
static _Atomic int nvmtl_ws_marks_on = -1;
static _Atomic uint64_t nvmtl_ws_marks_checked;
static BOOL nvmtl_ws_kernel_waits(void) {
    static int ws = -1;
    if (ws < 0) ws = getprogname() && !strcmp(getprogname(), "WindowServer") && !getenv("NVMTL_WS_WAIT_COMPLETION");
    if (!ws) return NO;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (atomic_load(&nvmtl_ws_marks_on) < 0 || now - atomic_load(&nvmtl_ws_marks_checked) > 1000000000ull) {
        const int on = nvmtl_vk_surface_gpu_mark(0, 0) == 0;   // surface 0: a probe the kernel answers and ignores
        if (on != atomic_exchange(&nvmtl_ws_marks_on, on))
            nvlog("WindowServer frame completion: %s", on ? "the swap waits in NVAccel (no composite wait here)" : "waiting for each composite here");
        atomic_store(&nvmtl_ws_marks_checked, now);
    }
    return atomic_load(&nvmtl_ws_marks_on) == 1;
}
static const void *const nvmtl_ws_marks_key = &nvmtl_ws_marks_key;
static BOOL nvmtl_ws_mark(uint32_t sid, BOOL pending) { return nvmtl_vk_surface_gpu_mark(sid, pending) == 0; }
// Marking WindowServer's surfaces newest in VRAM at commit is only safe when NVAccel's page-off waits for a pending
// surface (NVAccelSurfaceWait). Without that wait a CPU lock or a copied present pages the surface off while the GPU
// is still drawing it: blank window panes, a torn band, a Dock without its icons. Such an accelerator (a package that
// pairs this plugin with an older one) keeps the ordering it was built for: the surface is marked newest after the GPU
// has finished, and the pending marks are released when the whole command buffer has. Read once per process.
static BOOL nvmtl_ws_surface_wait(void) {
    static int on = -1;
    if (on < 0) {
        on = nvmtl_vk_accel_surface_wait() ? 1 : 0;
        nvlog("WindowServer surfaces: %s", on ? "marked newest in VRAM at commit (NVAccel's page-off waits for the GPU)"
                                              : "marked newest after the GPU finishes (NVAccel's page-off does not wait)");
    }
    return on == 1;
}
// What one WindowServer command buffer holds: the surfaces it marked pending in the kernel, and the textures whose shared
// VRAM its commit marked newest. early is fixed at commit (nvmtl_ws_surface_wait): the marks are released part by part.
@interface NVMTLSurfaceHolds : NSObject { @public NSMutableSet *ids; NSSet *dirtied; BOOL early; } @end
@implementation NVMTLSurfaceHolds @end
// A texture whose part has landed while its surface is still held, published by the holder that releases it last.
// dirtied: the commit marked its VRAM newest, so publication is bookkeeping only (nvmtlSurfaceOutDirtied:).
@interface NVMTLDeferredPublication : NSObject { @public NVMTLTexture *texture; BOOL dirtied; __weak NVMTLCommandBuffer *owner; } @end
@implementation NVMTLDeferredPublication @end
// The kernel keeps one pending bit per surface, with no owner. WindowServer commits overlapping command buffers that
// write the same surface, so the holders are counted here and the kernel mark is released only when the last of them has
// finished with it; an older command buffer finishing first would otherwise release a surface the newer one still writes.
// With the early ordering nothing is published while its surface is still held. A dirtied texture's bookkeeping would
// call the surface current with another write in flight; a full publication (a private copy, or a texture whose commit
// mark was refused) locks the surface, and that lock's page-off would wait for a mark only this completion thread can
// release. Those textures wait in nvmtl_ws_deferred for the holder that releases the surface last.
// The lock is its own, never the command-buffer class lock, and nothing that can wait for the accelerator runs under it:
// a page-off waiting for a mark holds the accelerator lock, and the release it waits for must always get through.
static NSCountedSet *nvmtl_ws_pending_holds;
static NSMutableSet *nvmtl_ws_unmarked, *nvmtl_ws_failed;
static NSMutableDictionary<NSNumber *, NSMutableArray<NVMTLDeferredPublication *> *> *nvmtl_ws_deferred;
static NSMutableDictionary<NSNumber *, NSNumber *> *nvmtl_ws_dirtied_seed;
static BOOL nvmtl_opt_wsmark_on(void) {
    static _Atomic uint64_t next; static _Atomic int on;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t due = atomic_load_explicit(&next, memory_order_relaxed);
    if (now >= due && atomic_compare_exchange_strong(&next, &due, now + 250000000ull)) {
        int v = nvmtl_ws_opt_on("wsmark");
        if (v != atomic_exchange_explicit(&on, v, memory_order_relaxed))
            nvlog("opt: ws_mark_pending dedup %s", v ? "ON" : "OFF");
    }
    return atomic_load_explicit(&on, memory_order_relaxed) != 0;
}
static NSObject *nvmtl_ws_lock(void) {
    static NSObject *lock; static dispatch_once_t once;
    dispatch_once(&once, ^{ lock = [NSObject new]; });
    return lock;
}
static void nvmtl_ws_defer(NVMTLCommandBuffer *owner, NVMTLTexture *t, BOOL dirtied, uint32_t sid) {
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_deferred) nvmtl_ws_deferred = [NSMutableDictionary new];
        NSMutableArray *waiting = nvmtl_ws_deferred[@(sid)];
        if (!waiting) nvmtl_ws_deferred[@(sid)] = waiting = [NSMutableArray new];
        // a texture written again keeps only its latest place in the order: published at its earlier place, a private
        // copy written between the two would be copied out after it and leave the older pixels current
        for (NSUInteger i = 0; i < waiting.count; i++) if (((NVMTLDeferredPublication *)waiting[i])->texture == t) { [waiting removeObjectAtIndex:i]; break; }
        NVMTLDeferredPublication *d = [NVMTLDeferredPublication new];
        d->texture = t; d->dirtied = dirtied; d->owner = owner;
        [waiting addObject:d];
    }
}
// One holder lets go of a surface. The last one releases the kernel mark and moves the textures waiting for it to settled.
// Cross-frame cache of surfaces already marked VRAM-newest in NVAccel at a given (sid, seed, allocSize).
// NVAccel never clears vramNewest/fPluginWroteCookie on flip or GPU-mark release; only a CPU lock/page-off
// clears it, which always advances IOSurfaceGetSeed. 5s TTL bounds staleness across rare sid reuse.
#define NVMTL_WSDC_N 256
typedef struct { uint32_t sid, seed; size_t alloc_size; uint64_t stamp_ns; } nvmtl_wsdc_ent;
static nvmtl_wsdc_ent g_wsdc[NVMTL_WSDC_N];
static os_unfair_lock g_wsdc_lock = OS_UNFAIR_LOCK_INIT;
static int nvmtl_wsdc_hit(uint32_t sid, uint32_t seed, size_t alloc_size, uint64_t now) {
    const uint32_t h = (sid * 2654435761u) & (NVMTL_WSDC_N - 1u);
    os_unfair_lock_lock(&g_wsdc_lock);
    for (uint32_t p = 0; p < 4; p++) {
        nvmtl_wsdc_ent *e = &g_wsdc[(h + p) & (NVMTL_WSDC_N - 1u)];
        if (e->sid == sid) {
            int ok = (e->seed == seed && e->alloc_size == alloc_size && now >= e->stamp_ns && (now - e->stamp_ns) < 30000000000ull);
            os_unfair_lock_unlock(&g_wsdc_lock);
            return ok;
        }
    }
    os_unfair_lock_unlock(&g_wsdc_lock);
    return 0;
}
static void nvmtl_wsdc_put(uint32_t sid, uint32_t seed, size_t alloc_size, uint64_t now) {
    const uint32_t h = (sid * 2654435761u) & (NVMTL_WSDC_N - 1u);
    os_unfair_lock_lock(&g_wsdc_lock);
    uint32_t pick = h, oldest = h; uint64_t old_ts = UINT64_MAX;
    for (uint32_t p = 0; p < 4; p++) {
        uint32_t idx = (h + p) & (NVMTL_WSDC_N - 1u);
        if (g_wsdc[idx].sid == sid || g_wsdc[idx].sid == 0) { pick = idx; oldest = idx; break; }
        if (g_wsdc[idx].stamp_ns < old_ts) { old_ts = g_wsdc[idx].stamp_ns; oldest = idx; }
    }
    nvmtl_wsdc_ent *e = &g_wsdc[oldest];
    e->sid = sid; e->seed = seed; e->alloc_size = alloc_size; e->stamp_ns = now;
    (void)pick;
    os_unfair_lock_unlock(&g_wsdc_lock);
}
static void nvmtl_ws_release(NVMTLSurfaceHolds *holds, uint32_t sid, NSMutableArray *settled, BOOL success) {
    NSNumber *n = @(sid);
    @synchronized (nvmtl_ws_lock()) {
        if (![holds->ids containsObject:n]) return;
        [holds->ids removeObject:n];
        if (!success) {
            if (!nvmtl_ws_failed) nvmtl_ws_failed = [NSMutableSet new];
            [nvmtl_ws_failed addObject:n];
        }
        [nvmtl_ws_pending_holds removeObject:n];
        if ([nvmtl_ws_pending_holds countForObject:n]) return;
        const BOOL failed = [nvmtl_ws_failed containsObject:n];
        if (!failed && ![nvmtl_ws_unmarked containsObject:n]) nvmtl_ws_mark(sid, NO);
        [nvmtl_ws_failed removeObject:n];
        [nvmtl_ws_unmarked removeObject:n];
        if (failed) { [nvmtl_ws_deferred removeObjectForKey:n]; return; }
        NSArray *waiting = nvmtl_ws_deferred[n];
        if (waiting) { [settled addObjectsFromArray:waiting]; [nvmtl_ws_deferred removeObjectForKey:n]; }
    }
}
// Publishes what was waiting, after the marks are released. Returns NO when one of cb's own textures could not be
// published (its command buffer fails, as before); another command buffer's has already completed, so that is logged.
static BOOL nvmtl_ws_publish_settled(NSArray *settled, NVMTLCommandBuffer *cb) {
    BOOL ok = YES;
    for (NVMTLDeferredPublication *d in settled) {
        if (d->dirtied ? [d->texture nvmtlSurfaceOutDirtied:YES] : [d->texture nvmtlSurfaceOut]) continue;
        if (cb && d->owner == cb) ok = NO;
        else nvlog("WindowServer surface %u: publication after its last write refused", (unsigned)IOSurfaceGetID(d->texture->_surf));
    }
    return ok;
}
// Commit, OUTSIDE the command-buffer class lock and before the pending-write records are stamped: the surfaces this
// command buffer writes are marked pending in the kernel before commit returns, so WindowServer's swap that follows finds
// the marks; with the early ordering their shared VRAM is first marked newest.
// A normal IOSurfaceLock waits for GPU work still in flight on the surface (only kIOSurfaceLockAvoidSync skips that),
// and WindowServer relies on it: a window capture locks the surface it is still drawing (SkyLight's
// do_finish_and_clear_capture_state). The VRAM copy was marked newest only after the GPU finished, so a lock that came
// first found the system copy current and read zeros (black screenshots, blank Dock thumbnails, black lock screen).
// Marked here, the lock pages the surface off, and the page-off waits for the pending mark to clear.
// The VRAM mark takes the accelerator lock, which a page-off waiting for a pending surface holds until the completion
// thread releases that surface. So it runs outside the class lock (the completion thread takes that one between command
// buffers), and before this command buffer's own pending marks: with those in first, a page-off of a surface this
// command buffer writes would wait for it, and it cannot complete while its commit waits here. Either way only the
// kernel's 100 ms bound would end the wait, and the page-off would then copy unfinished pixels.
// The VRAM mark moves the IOSurface seed, so the pending-write records are stamped after it
// (nvmtl_surface_register_writes): a record stamped before the move matched nothing, every frame's read of the surface
// still in flight took the CPU path (page-off, wait, 8 MB upload) on the compositor's thread, and a 144 Hz desktop ran
// at 90 frames a second.
static void nvmtl_ws_dirty_async(NVMTLTexture *t, uint32_t sid, uint32_t plane, size_t asz) {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("nvmtl.ws-dirty", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    });
    dispatch_async(q, ^{
        if (!t || !t->_surf || !t->_vramOn) return;
        if (nvmtl_vk_surface_dirty(sid, plane) != 0) return;
        const uint32_t newSeed = IOSurfaceGetSeed(t->_surf);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (plane == 0) nvmtl_wsdc_put(sid, newSeed, asz, now);
        @synchronized (nvmtl_surface_sync(t)) {
            t->_surfSeed = newSeed;
            t->_surfSynced = YES;
            t->_surfGen = nvmtl_vram_tag_bump(t->_surf, t->_plane, newSeed);
        }
        @synchronized ([NVMTLCommandBuffer class]) {
            if (nvmtl_surface_writers) {
                id key = @(((uint64_t)sid << 8) | (plane & 0xffu));
                for (id queue in nvmtl_surface_writers.keyEnumerator) {
                    NSDictionary *writes = [nvmtl_surface_writers objectForKey:queue];
                    NVMTLPendingSurfaceWrite *w = writes[key];
                    if (w) w->seed = newSeed;
                }
            }
        }
    });
}
static void nvmtl_ws_mark_pending(NVMTLCommandBuffer *cb) {
    if (!nvmtl_ws_kernel_waits()) { cb->_wsMustWait = YES; return; }
    NSMutableSet *ids = nil;
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) if (t->_surf) {
            if (!ids) ids = [NSMutableSet new];
            [ids addObject:@(IOSurfaceGetID(t->_surf))];
        }
    }
    if (!ids) return;
    NVMTLSurfaceHolds *holds = [NVMTLSurfaceHolds new];
    holds->ids = ids; holds->early = nvmtl_ws_surface_wait();
    const BOOL dedup = nvmtl_opt_wsmark_on();
    if (holds->early) {
        // One kernel mark per surface plane per commit. When dedup is on and a surface is ALREADY held pending
        // by an earlier in-flight CB in this process (so no page-off can have intervened) at the same seed,
        // skip the redundant nvmtl_vk_surface_dirty ioctl too.
        NSMutableSet *dirtied = [NSMutableSet new];
        NSMutableDictionary<NSNumber *, NSNumber *> *marked = [NSMutableDictionary new];
        const uint64_t now_dc = dedup ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        for (NVMTLSubmissionPart *part in cb->_parts) {
            if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *t in part->surfaces) {
                if (!t->_surf || !t->_vramOn) continue;
                const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf), plane = (uint32_t)t->_plane;
                NSNumber *key = @(((uint64_t)sid << 8) | (plane & 0xffu)), *done = marked[key];
                if (!done) {
                    BOOL skipDirty = NO;
                    const size_t asz = (dedup && plane == 0) ? IOSurfaceGetAllocSize(t->_surf) : 0;
                    if (dedup && plane == 0) {
                        const uint32_t curSeed = IOSurfaceGetSeed(t->_surf);
                        if (nvmtl_wsdc_hit(sid, curSeed, asz, now_dc)) skipDirty = YES;
                    }
                    if (skipDirty) {
                        done = @0;
                    } else {
                        int rc = dedup ? nvmtl_vk_surface_dirty_try(sid, plane) : nvmtl_vk_surface_dirty(sid, plane);
                        if (rc > 0 && dedup) {
                            nvmtl_ws_dirty_async(t, sid, plane, asz);
                            static _Atomic uint64_t offloaded;
                            const uint64_t n = atomic_fetch_add_explicit(&offloaded, 1, memory_order_relaxed) + 1;
                            if (!(n & (n - 1))) nvlog("opt: ws_mark_pending offloaded %llu contended dirty marks off ws_main_thread", (unsigned long long)n);
                        }
                        done = @(rc);
                        if (rc == 0 && dedup && plane == 0) {
                            const uint32_t newSeed = IOSurfaceGetSeed(t->_surf);
                            nvmtl_wsdc_put(sid, newSeed, asz, now_dc);
                        }
                    }
                    marked[key] = done;
                }
                if (!done.intValue) [dirtied addObject:t];
            }
        }
        holds->dirtied = dirtied;
    }
    @synchronized (nvmtl_ws_lock()) {
        if (!nvmtl_ws_pending_holds) nvmtl_ws_pending_holds = [NSCountedSet new];
        for (NSNumber *n in ids) {
            const NSUInteger prev = [nvmtl_ws_pending_holds countForObject:n];
            [nvmtl_ws_pending_holds addObject:n];
            if (!dedup || !prev || [nvmtl_ws_unmarked containsObject:n]) {
                if (nvmtl_ws_mark(n.unsignedIntValue, YES)) [nvmtl_ws_unmarked removeObject:n];
                else {
                    cb->_wsMustWait = YES;
                    if (!nvmtl_ws_unmarked) nvmtl_ws_unmarked = [NSMutableSet new];
                    [nvmtl_ws_unmarked addObject:n];
                }
            }
        }
    }
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, holds, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// The GPU has finished part index of cb. Without the early ordering, returns every texture of the part for nvmtlSurfaceOut
// and keeps the marks until the end of the command buffer (nvmtl_ws_mark_ready), as before. With it, returns nothing:
// this command buffer's mark on a surface is released after the last of its parts that writes the surface, and settled
// receives what the releases freed, to be published after them (a CPU lock waiting in the page-off for a mark holds the
// surface's lock, which publication takes). Released earlier, the swap or a capture would read the surface with a later
// part's write still in flight.
static NSArray *nvmtl_ws_part_landed(NVMTLCommandBuffer *cb, NSUInteger index, NSMutableArray *settled) {
    NVMTLSubmissionPart *part = cb->_parts[index];
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    NSMutableArray *publish = [NSMutableArray new];
    if (!holds || !holds->early) { for (NVMTLTexture *t in part->surfaces) [publish addObject:t]; return publish; }
    NSMutableArray *last = [NSMutableArray new];
    for (NVMTLTexture *t in part->surfaces) {
        if (!t->_surf) { [publish addObject:t]; continue; }
        const uint32_t sid = (uint32_t)IOSurfaceGetID(t->_surf);
        // deferred before the release below, so the release that turns out to be the last one publishes it
        nvmtl_ws_defer(cb, t, [holds->dirtied containsObject:t], sid);
        BOOL later = NO;
        for (NSUInteger i = index + 1; i < cb->_parts.count && !later; i++) {
            NVMTLSubmissionPart *next = cb->_parts[i];
            if (![next isKindOfClass:[NVMTLSubmissionPart class]]) continue;
            for (NVMTLTexture *other in next->surfaces) if (other->_surf && (uint32_t)IOSurfaceGetID(other->_surf) == sid) { later = YES; break; }
        }
        if (!later) [last addObject:@(sid)];
    }
    for (NSNumber *n in last) nvmtl_ws_release(holds, n.unsignedIntValue, settled, YES);
    return publish;
}
// The command buffer has finished (or failed): every hold it still has is released, and what was waiting is published.
static void nvmtl_ws_mark_ready(NVMTLCommandBuffer *cb, BOOL success) {
    NVMTLSurfaceHolds *holds = objc_getAssociatedObject(cb, nvmtl_ws_marks_key);
    if (!holds) return;
    NSArray *ids; @synchronized (nvmtl_ws_lock()) { ids = holds->ids.allObjects; }
    NSMutableArray *settled = [NSMutableArray new];
    for (NSNumber *n in ids) nvmtl_ws_release(holds, n.unsignedIntValue, settled, success);
    objc_setAssociatedObject(cb, nvmtl_ws_marks_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    (void)nvmtl_ws_publish_settled(settled, nil);
}
static void nvmtl_surface_finish_writes(NVMTLCommandBuffer *cb, BOOL success) {
    nvmtl_ws_mark_ready(cb, success);
    @synchronized ([NVMTLCommandBuffer class]) {
        NSMutableDictionary *writes = [nvmtl_surface_writers objectForKey:cb->_queue];
        for (id key in [writes.allKeys copy]) {
            NVMTLPendingSurfaceWrite *write = writes[key];
            if (!write->buffer || write->buffer == cb) [writes removeObjectForKey:key];
        }
        if (!writes.count) [nvmtl_surface_writers removeObjectForKey:cb->_queue];
        uint64_t bloom = 0;
        for (id queue in nvmtl_surface_writers.keyEnumerator) {
            NSDictionary *w = [nvmtl_surface_writers objectForKey:queue];
            for (NSNumber *k in w) bloom |= nvmtl_surf_bloom_bits([k unsignedLongLongValue]);
        }
        atomic_store_explicit(&g_pending_surf_bloom, bloom, memory_order_release);
        if (!bloom) atomic_store_explicit(&g_pending_surf_writers, 0, memory_order_release);
    }
}

static NSMutableDictionary *nvmtl_busy_latest;
static _Atomic uint64_t nvmtl_busy_seq;
static NSObject *nvmtl_busy_lock(void) { static NSObject *l; static dispatch_once_t once; dispatch_once(&once, ^{ l = [NSObject new]; }); return l; }
static BOOL nvmtl_busy_marks_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SURFACE_BUSY"), *me = getprogname();
        on = !(e && e[0] == '0') && !(me && !strcmp(me, "WindowServer")); }
    return on;
}
static void nvmtl_busy_mark_commit(NVMTLCommandBuffer *cb) {
    if (!nvmtl_busy_marks_on()) return;
    NSMutableDictionary *marks = nil;
    for (NVMTLSubmissionPart *part in cb->_parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *t in part->surfaces) {
            if (!t->_surf) continue;
            NSString *key = nvmtl_surface_writer_key(t);
            if (marks[key]) continue;
            if (!marks) marks = [NSMutableDictionary new];
            const uint64_t seq = atomic_fetch_add(&nvmtl_busy_seq, 1) + 1;
            marks[key] = @[t, @(seq)];
            @synchronized (nvmtl_busy_lock()) {
                if (!nvmtl_busy_latest) nvmtl_busy_latest = [NSMutableDictionary new];
                nvmtl_busy_latest[key] = @(seq);
                nvmtl_busy_write(t->_surf, t->_plane, seq, 0);
            }
        }
    }
    cb->_busyMarks = marks;
}
static void nvmtl_busy_mark_done(NVMTLCommandBuffer *cb) {
    NSDictionary *marks = cb->_busyMarks;
    if (!marks) return;
    cb->_busyMarks = nil;
    for (NSString *key in marks) {
        NSArray *m = marks[key]; NVMTLTexture *t = m[0]; const uint64_t seq = [m[1] unsignedLongLongValue];
        @synchronized (nvmtl_busy_lock()) {
            if ([nvmtl_busy_latest[key] unsignedLongLongValue] != seq) continue;
            [nvmtl_busy_latest removeObjectForKey:key];
            nvmtl_busy_write(t->_surf, t->_plane, seq, 1);
        }
    }
}

@implementation NVMTLSubmissionPart
- (void)dealloc {
    if (inflight) {
        nvlog("commit: G-SUB BUG - a part submitted ahead reached dealloc unfinished; finishing it now");
        if (nvmtl_gsub_finish(self) != 0) {
            (void)CFBridgingRetain(resources); (void)CFBridgingRetain(surfaces); (void)CFBridgingRetain(scratch);
            memset(&commands, 0, sizeof commands);
            return;
        }
    }
    nvmtl_part_host_leave(self);
    if (commands.cb) nvmtl_vk_cmd_abandon(&commands);
}
@end

static NSMutableArray<NVMTLCommandBuffer *> *nvmtl_pending_buffers;
static BOOL nvmtl_pumping;
// Serializes submit-ahead passes outside @synchronized([NVMTLCommandBuffer class]) so host-buffer memcpy and
// vkQueueSubmit never hold the global command-buffer class lock. Lock order: nvmtl_ahead_submit_lock -> class lock.
static pthread_mutex_t nvmtl_ahead_submit_lock = PTHREAD_MUTEX_INITIALIZER;
static BOOL nvmtl_gsub_ahead_on(void);
static void nvmtl_pump_buffers(void);
static BOOL nvmtl_async_commit_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ASYNC_COMMIT"); on = !(e && e[0] == '0');
        nvlog("commit: %s (NVMTL_ASYNC_COMMIT=%s)", on ? "ASYNC (default) - execution worker, submit ahead, queue capacity enforced" : "synchronous (NVMTL_ASYNC_COMMIT=0)", e ? e : "unset"); }
    return on;
}
static _Atomic unsigned long long gSkipEmpty;
static int nvmtl_skip_empty_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SKIP_EMPTY"); on = !(e && e[0] == '0');
        nvlog("commit: empty submission parts %s (NVMTL_SKIP_EMPTY=%s)", on ? "are NOT submitted" : "are submitted as before b78", e ? e : "unset"); }
    return on;
}

@implementation NVMTLCommandBuffer (EventSubmission)
- (void)nvmtlReserveQueue {
    if (_reservation) return;
    NVMTLQueueReservation *r = [NVMTLQueueReservation new]; r->buffer = self;
    _reservation = r;
    if (!_queue->_reservations) _queue->_reservations = [NSMutableArray new];
    [_queue->_reservations addObject:r];
}
- (void)nvmtlReleaseReservation {
    if (_reservation) [_queue->_reservations removeObjectIdenticalTo:_reservation];
    _reservation = nil;
}
- (void)nvmtlSealPartWithSignal:(id)event value:(uint64_t)value restart:(BOOL)restart {
    if (!_parts) _parts = [NSMutableArray new];
    nvmtl_g79_flush(self);
    nvmtl_tileload_flush(self);
    nvmtl_cb_snap_invalidate(self, YES);
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->commands = _c;
    memset(&_c, 0, sizeof(_c));
    if (_resources && (((NVMTLResSet *)_resources)->_hasCopyCand & 2u)) _wsHostCopies = YES;
    part->resources = [(NVMTLResSet *)_resources nvmtlTakeAll]; part->surfaces = [_surfDirty copy];
    part->hostWritten = [_hostWritten copy]; [_hostWritten removeAllObjects];
    part->scratch = [_scratch copy]; part->signalEvent = event; part->value = value;
    part->encoders = _nEnc - _nEncSealed; _nEncSealed = _nEnc;
    if (_g79Sig.count) { part->signals = [_g79Sig copy]; [_g79Sig removeAllObjects]; }
    [_parts addObject:part];
    [_surfDirty removeAllObjects]; [_scratch removeAllObjects];
    // The repeated-setBytes cache points at ring chunks without owning them; the part now owns those chunks and frees
    // them when it completes, which can happen while this command buffer is still being encoded. A cache entry that
    // outlived its chunk was bound and retained again by the next identical setBytes, and the compute encoder's binding
    // table later released a freed object (mediaanalysisd under MPS convolution, endEncoding / .cxx_destruct).
    memset(_g79BRing, 0, sizeof _g79BRing); memset(_g79BLen, 0, sizeof _g79BLen);
    // Recording goes on after this seal, and the encoders' binding tables still name these resources by raw Vulkan
    // handle: a later dispatch snapshots them again without rebinding. The command buffer keeps holding them until it
    // completes, as Metal's do. WAS: only the part held them, so a texture the app had released died when that part
    // completed and the next dispatch wrote its destroyed image view (NVK abort in get_sampled_image_view_desc under
    // nvk_UpdateDescriptorSets: mediaanalysisd, Safari, wallpapers).
    if (restart) for (id o in (NVMTLResSet *)part->resources) [(NVMTLResSet *)_resources addObject:o];
    if (restart && nvmtl_vk_cmd_begin(&_queue->_q, &_c)) {
        _cbError = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory
            userInfo:@{NSLocalizedDescriptionKey:@"Could not allocate recording after event boundary"}];
    }
}
- (void)nvmtlRecordWait:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        BOOL self_ = NO;
        for (NSArray *p in _g79Promised) if (p[0] == event && [p[1] unsignedLongLongValue] >= value) { self_ = YES; break; }
        BOOL held = !self_ && [event respondsToSelector:@selector(signaledValue)]
            && ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)) >= value;
        if (self_ || held) {
            if (_g79C2C && nvmtl_g79_on(NVMTL_G79_WFOLD)) { _g79Owed = YES; nvmtl_g79_count(G79C_WAITFOLD); }
            else if (_c.cb) { nvmtl_vk_cmd_barrier(&_c); _g79Owed = NO; _g79C2C = NO; }
            nvmtl_g79_count(self_ ? G79C_WAITSELF : G79C_WAITHELD);
            return;
        }
        nvmtl_g79_count(G79C_WAITSPLIT);
    }
    [self nvmtlSealPartWithSignal:nil value:0 restart:YES];
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->waitEvent = event; part->value = value; [_parts addObject:part];
}
- (void)nvmtlRecordSignal:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        if (!_g79Sig) _g79Sig = [NSMutableArray new];
        if (!_g79Promised) _g79Promised = [NSMutableArray new];
        [_g79Sig addObject:@[event, @(value)]]; [_g79Promised addObject:@[event, @(value)]];
        nvmtl_g79_count(G79C_SIGRIDE);
        return;
    }
    [self nvmtlSealPartWithSignal:event value:value restart:YES];
}
- (void)nvmtlDispatchHandlers:(NSArray *)handlers scheduled:(BOOL)scheduled {
    if (!handlers.count) return;
    dispatch_queue_t order;
    dispatch_queue_t target;
    // the class, not the queue: apps may hold @synchronized(queue) while they wait for this command buffer
    @synchronized ([NVMTLCommandQueue class]) {
        if (!_queue->_callbackOrderQueue)
            _queue->_callbackOrderQueue = dispatch_queue_create("com.nvmtl.command-callbacks", DISPATCH_QUEUE_SERIAL);
        order = _queue->_callbackOrderQueue;
        target = _queue->_completionQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    }
    for (NSUInteger i = 0; i < handlers.count; ++i) {
        dispatch_group_enter(_callbackGroup);
        if (scheduled) dispatch_group_enter(_scheduledGroup);
    }
    dispatch_async(order, ^{
        dispatch_sync(target, ^{
            for (MTLCommandBufferHandler handler in handlers) {
                handler(self);
                if (scheduled) dispatch_group_leave(self->_scheduledGroup);
                dispatch_group_leave(self->_callbackGroup);
            }
        });
    });
}
- (void)nvmtlMarkScheduled {
    if (_scheduleAfterPublish) return;
    [_completionCondition lock];
    if (!_wasScheduled) {
        _wasScheduled = YES; _cbstatus = MTLCommandBufferStatusScheduled;
        NSArray *handlers = [_scheduledHandlers copy]; [_scheduledHandlers removeAllObjects];
        [self nvmtlDispatchHandlers:handlers scheduled:YES];
        [_completionCondition broadcast];
    }
    [_completionCondition unlock];
}
- (void)nvmtlCollectDeviceTiming:(nvk_cmdbuf *)commands {
    if (!commands->timing.valid) { _gpuTimingInvalid = YES; return; }
    if (!_gpuTimingSeen) { _gpuTiming = commands->timing; _gpuTimingSeen = YES; }
    else {
        _gpuTiming.end_tick = commands->timing.end_tick;
        _gpuTiming.host_after_ns = commands->timing.host_after_ns;
    }
}
- (void)nvmtlUpdateScheduleAfterPublish {
    // Computed at commit once _present and all sealed parts are final; compares root texture `r == drawable` so texture
    // views of the presented drawable (and parts sealed before presentDrawable:) are handled accurately.
    static int after = -1;
    if (after < 0) after = nvmtl_schedule_after_mode_ui(getenv("NVMTL_SCHEDULE_AFTER_SURFACE_WRITES"), getprogname());
    if (!after) return;
    NVMTLTexture *drawable = _present ? (_present->_parent ?: _present) : nil;
    for (NVMTLSubmissionPart *part in _parts) {
        if (![part isKindOfClass:[NVMTLSubmissionPart class]]) continue;
        for (NVMTLTexture *s in part->surfaces) {
            NVMTLTexture *r = s->_parent ? s->_parent : s;
            if (r == drawable) continue;
            if (after == 1 || (r->_surf && !r->_vramOn && (after != 3 || IOSurfaceGetPlaneCount(r->_surf) > 1))) {
                _scheduleAfterPublish = YES;
                return;
            }
        }
    }
}
- (void)nvmtlFinishExecution:(NSError *)error {
    // The ahead pass can run on another thread (nvmtl_ahead_kick). Close the parts to it first, so it cannot submit a
    // part this loop has already passed: that part's fence and its in-flight slot would never come back.
    @synchronized ([NVMTLCommandBuffer class]) { _partsRetiring = YES; }
    // Wait for any in-progress unlocked submit-ahead on nvmtl.ahead to publish its inflight handle before scanning _parts.
    if (nvmtl_gsub_ahead_on()) { pthread_mutex_lock(&nvmtl_ahead_submit_lock); pthread_mutex_unlock(&nvmtl_ahead_submit_lock); }
    for (NSUInteger i = _nextPart; i < _parts.count; i++) {
        NVMTLSubmissionPart *p = _parts[i];
        if (![p isKindOfClass:[NVMTLSubmissionPart class]] || !p->inflight) continue;
        int result = nvmtl_gsub_finish(p);
        nvmtl_part_host_leave(p);
        if (!result) [self nvmtlCollectDeviceTiming:&p->commands];
        else {
            _gpuTimingInvalid = YES;
            if (!error) error = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey: @"GPU completion failed while draining submissions"}];
        }
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:p];
        }
    }
    // Clear BOTH kernel NVAccel surface holds and userland IOSurface busy marks BEFORE firing scheduledHandlers
    // or [drawable present]: otherwise WindowServer can composite the handed-off surface while nvSurfWaitReady
    // or NVMTLBusyAt still reads busy and stalls its main thread.
    nvmtl_surface_finish_writes(self, !error);
    nvmtl_busy_mark_done(self);
    if (_scheduleAfterPublish) { _scheduleAfterPublish = NO; [self nvmtlMarkScheduled]; }
    if (!error && _presentations.count) {
        // Present on a serial queue of its own, in order, not on the execution queue: -[CAMetalDrawable present] takes the
        // layer's lock, which -[CAMetalLayer nextDrawable] holds on the app's thread, and a hook inside nextDrawable (the
        // Metal HUD creating its font texture) waits for a command buffer queued behind this one. WAS: inline here, a
        // deadlock (No Man's Sky with MetalForceHudEnabled: white window, main thread in waitUntilCompleted, the execution
        // queue in present). NVMTL_PRESENT_INLINE=1: the old inline presents.
        if (_present) nvmtl_present_dump(_present->_parent ?: _present);   // the finished drawable, before it is handed over
        static dispatch_queue_t presentQ; static int inl = -1; static dispatch_once_t once;
        dispatch_once(&once, ^{
            const char *e = getenv("NVMTL_PRESENT_INLINE"); inl = e && *e && *e != '0';
            presentQ = dispatch_queue_create("nvmtl.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        });
        if (inl) { for (dispatch_block_t action in _presentations) action(); }
        else { NSArray *actions = [_presentations copy]; dispatch_async(presentQ, ^{ for (dispatch_block_t action in actions) action(); }); }
    }
    [_presentations removeAllObjects]; _present = nil;
    double deviceStart = 0, deviceEnd = 0;
    if (!error && _gpuTimingSeen && !_gpuTimingInvalid)
        (void)nvmtl_vk_interval_seconds(&_gpuTiming, &deviceStart, &deviceEnd);
    [_completionCondition lock];
    _gpuStart = deviceStart; _gpuEnd = deviceEnd;
    _legacyKernelEnd = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
    _cbError = error; _cbstatus = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    _executionDone = YES;
    [_completionCondition unlock];
    @synchronized ([NVMTLCommandBuffer class]) { [_parts removeAllObjects]; }
    // A finished command buffer lets go of everything only its GPU work needed: the setBytes ring and the scratch
    // buffers it filled, and any resources still listed on it. Apple's command buffers do the same. An app's
    // autorelease pool can keep thousands of finished command buffers alive during a long loop (Geekbench 7 does),
    // and holding these until the command buffer itself died filled VRAM until allocations were refused.
    [_scratch removeAllObjects]; _e78Ring = nil; _e78RingOff = 0; memset(_g79BRing, 0, sizeof _g79BRing);
    [(NVMTLResSet *)_resources removeAllObjects]; [_stTwins removeAllObjects];
    nvmtl_tileload_release_cb(self);
    // Applications may retain completed command buffers. Pending overwrite
    // bookkeeping must not keep their IOSurfaces and VRAM alive indefinitely.
    [_surfOverwrites removeAllObjects]; _surfOverwrites = nil;
    [_surfWaited removeAllObjects]; _surfWaited = nil;
    [_hostWritten removeAllObjects]; _hostWritten = nil;
    if (!error) nvmtl_res2_cb_done(self);
    [self nvmtlReleaseCapacity];
}
- (void)nvmtlFinishCallbacks {
    if (_gpuEnd > _gpuStart && (_gpuEnd - _gpuStart) >= 0.0055)
        nvmtl_vk_boost_note_work(60u);
    if (nvmtl_cbt_on() && _cbtSeq)
        // C seq create commit firstSubmit gpuStart gpuEnd fenceSeen done nEnc nDispatch firstKernel (ns, CLOCK_UPTIME_RAW)
        nvmtl_cbt_line("C %llu %llu %llu %llu %llu %llu %llu %llu %u %u %s\n", (unsigned long long)_cbtSeq,
            (unsigned long long)_cbtCreate, (unsigned long long)_cbtCommit, (unsigned long long)(_legacyKernelStart * 1e9),
            (unsigned long long)(_gpuStart * 1e9), (unsigned long long)(_gpuEnd * 1e9),
            (unsigned long long)(_gpuTimingSeen ? _gpuTiming.host_after_ns : 0), (unsigned long long)nvmtl_cbt_now(),
            _nEnc, _cbtND, _cbtK[0] ? _cbtK : "-");
    [_completionCondition lock];
    NSArray *handlers = [_handlers copy]; [_handlers removeAllObjects];
    [self nvmtlDispatchHandlers:handlers scheduled:NO];
    _completionReady = YES;
    [_completionCondition broadcast]; [_completionCondition unlock];
}
static unsigned nvmtl_gsub_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_GSUB_INFLIGHT"); int v = e ? atoi(e) : 16;
        cap = v < 1 ? 1 : v > 32 ? 32 : v;
        nvlog("commit: G-SUB submit-ahead %s, at most %d parts in flight (NVMTL_GSUB_INFLIGHT=%s)",
              nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) ? "ON" : "off", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static BOOL nvmtl_gsub_ahead_on(void) { return nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) && nvmtl_gsub_cap(); }
static NSMapTable *nvmtl_evfold_submitted;
static _Atomic unsigned long long gEvFold, gEvFoldEmpty;
static BOOL nvmtl_evfold_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_EVFOLD"); on = !(e && e[0] == '0');
        nvlog("commit: sub1 EVFOLD %s - an event wait whose signal is already in the channel %s (NVMTL_EVFOLD=%s)",
              on ? "ON" : "off", on ? "is ordered by the channel, no CPU hold" : "is held until the CPU reads the signal", e ? e : "unset"); }
    return on;
}
static uint64_t nvmtl_evfold_promised(id event) {
    return event ? [[nvmtl_evfold_submitted objectForKey:event] unsignedLongLongValue] : 0;
}
static void nvmtl_evfold_promise(id event, uint64_t value) {
    if (!event || !nvmtl_evfold_on()) return;
    if (!nvmtl_evfold_submitted) nvmtl_evfold_submitted = [NSMapTable weakToStrongObjectsMapTable];
    if (value > nvmtl_evfold_promised(event)) [nvmtl_evfold_submitted setObject:@(value) forKey:event];
}
static void nvmtl_evfold_promise_part(NVMTLSubmissionPart *part) {
    if (part->signalEvent) nvmtl_evfold_promise(part->signalEvent, part->value);
    for (NSArray *s in part->signals) nvmtl_evfold_promise(s[0], [s[1] unsignedLongLongValue]);
}
static void nvmtl_evfold_census(_Atomic unsigned long long *c, const char *what) {
    const unsigned long long k = atomic_fetch_add(c, 1) + 1;
    if (!(k & (k - 1))) nvlog("commit: sub1 EVFOLD %llu %s", k, what);
}
static void nvmtl_gsub_census(void) {
    const unsigned long long k = atomic_load(&gsub_ahead);
    if (k & (k - 1)) return;
    uint64_t s[9]; nvmtl_vk_gsub_nvk_stats(s, 9);
    nvlog("commit: G-SUB %llu parts submitted ahead, peak %llu in flight | NVK %s submits %llu acquires %llu cpuwaits %llu slotwaits %llu fifowaits %llu deferred %llu reaped %llu waits %llu",
          k, (unsigned long long)atomic_load(&gsub_peak), s[0] == ~0ull ? "G-SUB ABSENT" : s[0] ? "async" : "SYNC (NVRM_ASYNC=0)",
          (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
          (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8]);
}
// A texture over a copy-backed buffer must refresh the same bytes as a direct
// buffer binding. Keep direct managed-buffer writeback and copy each backing once.
static NSArray<NVMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly) {
    if (!resources) return nil;
    static Class clsResSet, clsBuf, clsTex, clsPin;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        clsResSet = [NVMTLResSet class];
        clsBuf = [NVMTLBuffer class];
        clsTex = [NVMTLTexture class];
        clsPin = [NVMTLHeapPin class];
    });
    if (object_getClass(resources) == clsResSet) {
        __unsafe_unretained NVMTLResSet *rs = (NVMTLResSet *)resources;
        if (!rs->_hasCopyCand || !rs->_cnt) return nil;
        NSMutableSet<NVMTLBuffer *> *copies = nil;
        const uint32_t n = rs->_cnt;
        const void *const *items = rs->_items;
        for (uint32_t i = 0; i < n; i++) {
            __unsafe_unretained id resource = (__bridge id)items[i];
            Class c = object_getClass(resource);
            if (c == clsPin) {
                __unsafe_unretained NVMTLHeapPin *pin = (NVMTLHeapPin *)resource;
                NSArray *nested = nvmtl_submission_copies([NSSet setWithArray:[pin allCopyCandidates]], writtenOnly);
                if (nested.count) { if (!copies) copies = [NSMutableSet new]; [copies addObjectsFromArray:nested]; }
                continue;
            }
            __unsafe_unretained NVMTLBuffer *buffer = nil;
            if (c == clsBuf) buffer = (NVMTLBuffer *)resource;
            else if (c == clsTex) {
                __unsafe_unretained NVMTLTexture *texture = (NVMTLTexture *)resource;
                if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                    !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
                buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
            } else if ([resource isKindOfClass:clsPin]) {
                NSArray *nested = nvmtl_submission_copies([NSSet setWithArray:[(NVMTLHeapPin *)resource allCopyCandidates]], writtenOnly);
                if (nested.count) { if (!copies) copies = [NSMutableSet new]; [copies addObjectsFromArray:nested]; }
                continue;
            } else if ([resource isKindOfClass:clsBuf]) buffer = (NVMTLBuffer *)resource;
            else if ([resource isKindOfClass:clsTex]) {
                __unsafe_unretained NVMTLTexture *texture = (NVMTLTexture *)resource;
                if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                    !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
                buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
            }
            const BOOL hostNeed = !writtenOnly && buffer && buffer->_hostPtr && !buffer->_hostImmutable;
            if (!buffer || (!hostNeed && !buffer->_shadow.map)) continue;
            if (!copies) copies = [NSMutableSet new];
            [copies addObject:buffer];
        }
        return copies.allObjects;
    }
    NSMutableSet<NVMTLBuffer *> *copies = nil;
    for (id resource in resources) {
        if ([resource isKindOfClass:clsPin]) {   // a used heap: its members with a host copy
            NVMTLHeapPin *pin = resource;
            NSArray *nested = nvmtl_submission_copies([NSSet setWithArray:[pin allCopyCandidates]], writtenOnly);
            if (nested.count) { if (!copies) copies = [NSMutableSet new]; [copies addObjectsFromArray:nested]; }
            continue;
        }
        NVMTLBuffer *buffer = nil;
        if ([resource isKindOfClass:clsBuf]) buffer = resource;
        else if ([resource isKindOfClass:clsTex]) {
            NVMTLTexture *texture = resource;
            if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
            buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
        }
        const BOOL hostNeed = !writtenOnly && buffer && buffer->_hostPtr && !buffer->_hostImmutable;
        if (!buffer || (!hostNeed && !buffer->_shadow.map)) continue;
        if (!copies) copies = [NSMutableSet new];
        [copies addObject:buffer];
    }
    return copies.allObjects;
}
static void nvmtl_prepare_submission_copies(NVMTLSubmissionPart *part) {
    if (part->copyInputsPrepared) return;
    // A sealed part's membership and its buffers' backing modes do not change.
    // The ahead pass can retry a held part many times: discover its upload
    // backings once, but refresh their bytes only when it actually submits.
    part->copyInputs = nvmtl_submission_copies(part->resources, NO);
    for (NVMTLBuffer *buffer in part->copyInputs) {
        if (buffer->_hostPtr && !buffer->_hostImmutable) { part->hasHostCopies = YES; break; }
    }
    part->copyInputsPrepared = YES;
}
// Called with nvmtl_ahead_submit_lock held and WITHOUT @synchronized([NVMTLCommandBuffer class]) held.
- (BOOL)nvmtlSubmitAhead {
    for (;;) {
        NVMTLSubmissionPart *part = nil;
        @synchronized ([NVMTLCommandBuffer class]) {
            // a commit still putting its kernel marks in (nvmtlSubmitWithEvents) must not reach the GPU before them
            if (_executionDone || _partsRetiring || _cbError || !_committed || _commitMarking) return NO;
            if (_nextSubmit < _nextPart) _nextSubmit = _nextPart;
            while (_nextSubmit < _parts.count) {
                if (atomic_load(&gsub_inflight) >= nvmtl_gsub_cap()) return NO;
                NVMTLSubmissionPart *cand = _parts[_nextSubmit];
                if (![cand isKindOfClass:[NVMTLSubmissionPart class]]) return NO;
                if (cand->claimed) return NO;
                if (cand->waitEvent) {
                    if (!nvmtl_evfold_on() || nvmtl_evfold_promised(cand->waitEvent) < cand->value) return NO;
                    cand->waitFolded = YES; _nextSubmit++; nvmtl_evfold_census(&gEvFold, "event waits ordered by the channel (no CPU hold)");
                    continue;
                }
                if (!cand->commands.cb) return NO;
                if (!cand->encoders && !cand->resources.count && !cand->surfaces.count && !cand->scratch.count && nvmtl_skip_empty_on()) {
                    if (!nvmtl_evfold_on() || (_nextSubmit + 1 >= _parts.count && (cand->signalEvent || cand->signals.count))) return NO;
                    [self nvmtlMarkScheduled];
                    if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
                    nvmtl_vk_cmd_abandon(&cand->commands);
                    cand->aheadEmpty = YES; _nextSubmit++;
                    nvmtl_evfold_promise_part(cand);
                    nvmtl_evfold_census(&gEvFoldEmpty, "empty split parts retired by the ahead pass");
                    continue;
                }
                cand->aheadSubmitting = YES;
                part = cand;
                break;
            }
            if (!part) return YES;
        }
        // Perform host buffer copies and vkQueueSubmit OUTSIDE @synchronized([NVMTLCommandBuffer class]) so concurrent
        // [cb commit] and nvmtl_surface_pending_write() calls never block on memcpy or NVRM submit ioctls.
        nvmtl_prepare_submission_copies(part);
        if ((part->hasHostCopies && getenv("NVMTL_GSUB_HOSTPTR_HOLD") && getenv("NVMTL_GSUB_HOSTPTR_HOLD")[0] == '1') ||
            !nvmtl_part_host_enter(part)) {
            @synchronized ([NVMTLCommandBuffer class]) { part->aheadSubmitting = NO; }
            return NO;
        }
        nvmtl_inflight *f = nvmtl_vk_inflight_new();
        if (!f) {
            nvmtl_part_host_leave(part);
            @synchronized ([NVMTLCommandBuffer class]) { part->aheadSubmitting = NO; }
            return NO;
        }
        for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        const uint64_t submitStart = _cbtSeq && nvmtl_cbt_on() ? nvmtl_cbt_now() : 0;
        const int r = nvmtl_vk_submit_begin(&part->commands, f);
        if (submitStart) {
            const uint64_t submitEnd = nvmtl_cbt_now();
            nvmtl_cbt_line("S %llu %llu %llu ahead %d\n", (unsigned long long)_cbtSeq,
                (unsigned long long)submitStart, (unsigned long long)submitEnd, r);
        }
        unsigned long long n;
        @synchronized ([NVMTLCommandBuffer class]) {
            _nextSubmit++;
            part->aheadSubmitting = NO;
            if (r) {
                nvmtl_part_host_leave(part);
                nvmtl_vk_inflight_free(f);
                part->aheadFailed = r;
                return NO;
            }
            n = atomic_fetch_add(&gsub_inflight, 1) + 1;
            part->inflight = f;
            nvmtl_evfold_promise_part(part);
        }
        if (n > atomic_load(&gsub_peak)) atomic_store(&gsub_peak, n);
        atomic_fetch_add(&gsub_ahead, 1);
        nvmtl_gsub_census();
    }
}
static void nvmtl_ahead_kick(void);
static void nvmtl_gsub_ahead_pass1(void);
static void nvmtl_gsub_ahead_pass(void) {
    pthread_mutex_lock(&nvmtl_ahead_submit_lock);
    for (int round = 0; round < 64; round++) {
        const unsigned long long before = atomic_load(&gEvFold);
        nvmtl_gsub_ahead_pass1();
        if (atomic_load(&gEvFold) == before) break;
    }
    pthread_mutex_unlock(&nvmtl_ahead_submit_lock);
}
static void nvmtl_gsub_ahead_try_direct(void) {
    if (!nvmtl_gsub_ahead_on()) return;
    if (pthread_mutex_trylock(&nvmtl_ahead_submit_lock) != 0) return;
    for (int round = 0; round < 64; round++) {
        const unsigned long long before = atomic_load(&gEvFold);
        nvmtl_gsub_ahead_pass1();
        if (atomic_load(&gEvFold) == before) break;
    }
    pthread_mutex_unlock(&nvmtl_ahead_submit_lock);
}
static void nvmtl_gsub_ahead_pass1(void) {
    NSMutableArray<NSArray *> *queueSnapshots = [NSMutableArray new];
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_pumping) return;
        NSMutableSet *queues = [NSMutableSet new];
        for (NVMTLCommandBuffer *cb in nvmtl_pending_buffers) {
            id q = cb->_queue;
            if (!q || [queues containsObject:q]) continue;
            [queues addObject:q];
            [queueSnapshots addObject:[cb->_queue->_reservations copy]];
        }
    }
    for (NSArray *reservations in queueSnapshots) {
        for (NVMTLQueueReservation *r in reservations) {
            NVMTLCommandBuffer *b = r->buffer;
            if (!b) continue;
            if (![b nvmtlSubmitAhead]) break;
        }
    }
}
- (BOOL)nvmtlAdvancePart {
    if (_executionDone) return NO;
    if (_cbError) { [self nvmtlFinishExecution:_cbError]; return YES; }
    if (_nextPart >= _parts.count) { [self nvmtlFinishExecution:nil]; return YES; }
    NVMTLSubmissionPart *part = _parts[_nextPart];
    BOOL ahead = NO, waitAhead = NO;   // claimed under the class lock: the commit-time pass stops at a claimed part
    @synchronized ([NVMTLCommandBuffer class]) {
        if (part->aheadSubmitting) waitAhead = YES;
        else { ahead = part->inflight || part->aheadFailed; part->claimed = YES; }
    }
    if (waitAhead) {
        // An unlocked submit-ahead pass is submitting this exact part right now: let it publish inflight/aheadFailed.
        pthread_mutex_lock(&nvmtl_ahead_submit_lock);
        pthread_mutex_unlock(&nvmtl_ahead_submit_lock);
        @synchronized ([NVMTLCommandBuffer class]) { ahead = part->inflight || part->aheadFailed; part->claimed = YES; }
    }
    if (part->waitEvent && !ahead && !part->waitFolded) {
        if (![part->waitEvent respondsToSelector:@selector(signaledValue)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot wait on an event from another backend"}]];
            return YES;
        }
        uint64_t have = ((uint64_t(*)(id,SEL))objc_msgSend)(part->waitEvent,@selector(signaledValue));
        if (have < part->value) { @synchronized ([NVMTLCommandBuffer class]) { part->claimed = NO; } return NO; }
    }
    if (!ahead && part->commands.cb && !part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        nvmtl_vk_cmd_abandon(&part->commands);
        const unsigned long long k = atomic_fetch_add(&gSkipEmpty, 1);
        if (!k || ((k + 1) & 0xFFF) == 0) nvlog("commit: %llu empty submission parts NOT submitted (no encoder, no resources) - each WAS a full submit + wait", k + 1);
    }
    if (part->commands.cb || ahead) {
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        int result;
        if (part->inflight) result = nvmtl_gsub_finish(part);
        else if (part->aheadFailed) result = part->aheadFailed;
        else {
            nvmtl_prepare_submission_copies(part);
            if (!nvmtl_part_host_enter(part)) {
                @synchronized ([NVMTLCommandBuffer class]) { part->claimed = NO; }
                return NO;
            }
            for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);
            // A worker-owned part is an ordering barrier until QueueSubmit has
            // accepted it. Publish that progress before waiting on its fence so
            // the ahead lane can issue later parts in the same queue.
            nvmtl_inflight *f = nvmtl_vk_inflight_new();
            if (!f) result = nvmtl_vk_submit_wait(&part->commands);
            else {
                const uint64_t submitStart = _cbtSeq && nvmtl_cbt_on() ? nvmtl_cbt_now() : 0;
                result = nvmtl_vk_submit_begin(&part->commands, f);
                if (submitStart) {
                    const uint64_t submitEnd = nvmtl_cbt_now();
                    nvmtl_cbt_line("S %llu %llu %llu worker %d\n", (unsigned long long)_cbtSeq,
                        (unsigned long long)submitStart, (unsigned long long)submitEnd, result);
                }
                if (!result) {
                    @synchronized ([NVMTLCommandBuffer class]) {
                        if (_nextSubmit <= _nextPart) _nextSubmit = _nextPart + 1;
                        nvmtl_evfold_promise_part(part);
                    }
                    if (nvmtl_gsub_ahead_on()) nvmtl_ahead_kick();
                    result = nvmtl_vk_submit_finish(f);
                }
                // Retain uncertain submission state on an error, as the ahead
                // path does; the owning part enters quarantine on device loss.
                if (!result) nvmtl_vk_inflight_free(f);
            }
        }
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            [nvmtl_quarantined_parts addObject:part];
        }
        if (result == 0) [self nvmtlCollectDeviceTiming:&part->commands];
        BOOL published = result == 0;
        if (published) {
            // the GPU has finished this part: its surfaces' kernel marks are released (nvmtl_ws_part_landed) before the
            // surface work below, which takes the surface's own lock
            NSMutableArray *settled = [NSMutableArray new];
            for (NVMTLTexture *texture in nvmtl_ws_part_landed(self, _nextPart, settled)) if (![texture nvmtlSurfaceOut]) published = NO;
            if (!nvmtl_ws_publish_settled(settled, self)) published = NO;
            for (NVMTLBuffer *buffer in nvmtl_submission_copies(part->resources, YES)) nvmtl_buffer_sync_out(buffer);
            for (NVMTLBuffer *buffer in part->hostWritten) nvmtl_buffer_sync_out(buffer);
        }
        nvmtl_part_host_leave(part);
        if (!published) {
            // -3: the command buffer was made after the GPU was lost. Metal reports a removed GPU as DeviceRemoved (11).
            if (result == -3) {
                [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:11
                    userInfo:@{NSLocalizedDescriptionKey:@"The GPU was lost; this command buffer was not executed"}]];
                return YES;
            }
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:result ? @"GPU event segment submission failed" : @"Could not publish event segment writes"}]];
            return YES;
        }
    }
    if (part->signalEvent) {
        if (![part->signalEvent respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(part->signalEvent,@selector(setSignaledValue:),part->value);
    }
    for (NSArray *s in part->signals) {
        id event = s[0];
        if (![event respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(event, @selector(setSignaledValue:), [s[1] unsignedLongLongValue]);
    }
    @synchronized ([NVMTLCommandBuffer class]) { _parts[_nextPart++] = [NSNull null]; }
    if (_nextPart == _parts.count) { nvtrace("COMPLETE cb %p t=%llu", (__bridge void *)self, (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000));
        [self nvmtlFinishExecution:nil]; }
    return YES;
}
extern _Atomic uint64_t gProbeLockNs, gProbeMarkNs, gProbeRegNs, gProbePumpNs;
extern void nvmtl_probe_slow(const char *, uint64_t);
extern int nvmtl_vk_probe_on(void);
- (void)nvmtlSubmitWithEvents {
    const int prb = nvmtl_vk_probe_on();
    uint64_t _t0 = prb ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
    @synchronized ([NVMTLCommandBuffer class]) {
        if (_committed) return;
        [self nvmtlReserveQueue];
        _committed = YES; _commitMarking = YES;
        if (!__atomic_load_n(&_rep, __ATOMIC_ACQUIRE)) __atomic_store_n(&_rep, nvmtl_ep_enter(), __ATOMIC_RELEASE);
        [_completionCondition lock]; _cbstatus = MTLCommandBufferStatusCommitted; [_completionCondition unlock];
        [self nvmtlSealPartWithSignal:nil value:0 restart:NO];
        [self nvmtlUpdateScheduleAfterPublish];
    }
    if (prb) { const uint64_t _dLock = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - _t0; atomic_fetch_add(&gProbeLockNs, _dLock); if (_dLock > 5000000ull) nvmtl_probe_slow("lock", _dLock); _t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
    nvmtl_ws_mark_pending(self);
    if (prb) { const uint64_t _dMark = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - _t0; atomic_fetch_add(&gProbeMarkNs, _dMark); if (_dMark > 5000000ull) nvmtl_probe_slow("mark", _dMark); _t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
    @synchronized ([NVMTLCommandBuffer class]) {
        _commitMarking = NO;
        nvmtl_surface_register_writes(self);
        if (prb) { const uint64_t _dReg = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - _t0; atomic_fetch_add(&gProbeRegNs, _dReg); if (_dReg > 5000000ull) nvmtl_probe_slow("reg", _dReg); _t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
        nvmtl_busy_mark_commit(self);
        if (!nvmtl_pending_buffers) nvmtl_pending_buffers = [NSMutableArray new];
        [nvmtl_pending_buffers addObject:self];
        nvmtl_pump_buffers();
        if (prb) { const uint64_t _dPump = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - _t0; atomic_fetch_add(&gProbePumpNs, _dPump); if (_dPump > 5000000ull) nvmtl_probe_slow("pump", _dPump); }
    }
}
@end

static void nvmtl_pump_buffers_sync(void) {
    @synchronized ([NVMTLCommandBuffer class]) {
        if (nvmtl_pumping) return;
        nvmtl_pumping = YES;
        BOOL progress;
        do {
            progress = NO;
            for (NVMTLCommandBuffer *cb in [nvmtl_pending_buffers copy]) {
                NSMutableArray *reservations = cb->_queue->_reservations;
                while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                    [reservations removeObjectAtIndex:0];
                if (reservations.firstObject != cb->_reservation) continue;
                if ([cb nvmtlAdvancePart]) progress = YES;
                if (cb->_executionDone) {
                    [cb nvmtlReleaseReservation];
                    [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                    [cb nvmtlFinishCallbacks];
                }
            }
        } while (progress);
        nvmtl_pumping = NO;
    }
}

static uint64_t nvmtl_pump_generation;
static BOOL nvmtl_commit_ahead_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_COMMIT_AHEAD"); on = !(e && e[0] == '0');
        nvlog("commit: submit-ahead %s (NVMTL_COMMIT_AHEAD=%s)", on ? "also runs at commit while the worker waits" : "runs on the worker only", e ? e : "unset"); }
    return on;
}
// The commit-time ahead pass submits (host copies in, vkQueueSubmit) with the class lock held. On the committing thread
// that stalled WindowServer's window drags on the 2.3.6 kexts within a few thousand flips (I-069, N-160 against N-166),
// so a commit only asks for a pass and returns; one pass at a time runs on nvmtl.ahead. A request that arrives while a
// pass runs makes it run once more, so no commit is left waiting for the worker.
static atomic_int nvmtl_ahead_state; // 0 idle, 1 running, 2 running and asked again
static void nvmtl_ahead_kick(void) {
    static dispatch_once_t once; static dispatch_queue_t ahead;
    dispatch_once(&once, ^{ ahead = dispatch_queue_create("nvmtl.ahead", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)); });
    if (atomic_exchange(&nvmtl_ahead_state, 2) != 0) return;
    dispatch_async(ahead, ^{
        do {
            atomic_store(&nvmtl_ahead_state, 1);
            @autoreleasepool { nvmtl_gsub_ahead_pass(); }
            int running = 1;
            if (atomic_compare_exchange_strong(&nvmtl_ahead_state, &running, 0)) break;
        } while (1);
    });
}
static void nvmtl_pump_buffers(void) {
    static dispatch_once_t once; static dispatch_queue_t worker;
    const BOOL async = nvmtl_async_commit_on();
    // The worker marks command buffers scheduled and completed, and WindowServer's and every app's main thread wait for
    // that (commitAndWaitUntilSubmitted, waitUntilScheduled). With no QoS it ran at priority 31-37 while those waiters
    // ran at 47-79, so under load a frame waited for a low-priority thread: 35 of 1501 WindowServer main-thread samples
    // in waitUntilScheduled during an App Store scroll. User-interactive like nvmtl.ahead and nvmtl.present.
    // NVMTL_EXEC_QOS=0: the old default-QoS queue.
    if (async) dispatch_once(&once, ^{
        const char *e = getenv("NVMTL_EXEC_QOS"); const BOOL hi = !(e && e[0] == '0');
        worker = dispatch_queue_create("nvmtl.execution", hi ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0) : DISPATCH_QUEUE_SERIAL);
        nvlog("commit: execution worker QoS %s (NVMTL_EXEC_QOS=%s)", hi ? "user-interactive" : "default", e ? e : "unset");
    });
    if (!async) { nvmtl_vk_clock_refresh(); nvmtl_pump_buffers_sync(); return; }
    @synchronized ([NVMTLCommandBuffer class]) {
        if (!nvmtl_pending_buffers.count) return;
        ++nvmtl_pump_generation;
        if (nvmtl_pumping) {
            // the worker may be blocked on an earlier part; without this the commit is scheduled only after that wait
            if (nvmtl_commit_ahead_on() && nvmtl_gsub_ahead_on()) nvmtl_ahead_kick();
            return;
        }
        nvmtl_pumping = YES;
        dispatch_async(worker, ^{
            for (;;) { @autoreleasepool {
                nvmtl_vk_clock_refresh();
                if (nvmtl_gsub_ahead_on()) nvmtl_gsub_ahead_try_direct();
                NSArray *batch; uint64_t generation;
                @synchronized ([NVMTLCommandBuffer class]) {
                    batch = [nvmtl_pending_buffers copy]; generation = nvmtl_pump_generation;
                }
                BOOL progress = NO;
                for (NVMTLCommandBuffer *cb in batch) {
                    BOOL eligible;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        NSMutableArray *reservations = cb->_queue->_reservations;
                        while (reservations.count && !((NVMTLQueueReservation *)reservations.firstObject)->buffer)
                            [reservations removeObjectAtIndex:0];
                        eligible = reservations.firstObject == cb->_reservation;
                    }
                    if (!eligible) continue;
                    if ([cb nvmtlAdvancePart]) progress = YES;
                    @synchronized ([NVMTLCommandBuffer class]) {
                        if (cb->_executionDone) {
                            [cb nvmtlReleaseReservation];
                            [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                            [cb nvmtlFinishCallbacks];
                        }
                    }
                }
                @synchronized ([NVMTLCommandBuffer class]) {
                    if (!progress && generation == nvmtl_pump_generation) {
                        nvmtl_pumping = NO; return;
                    }
                }
            } }
        });
    }
}

static uint64_t nvmtl_event_read(NSCondition *condition, uint64_t *storage) {
    [condition lock]; uint64_t value = *storage; [condition unlock]; return value;
}
static void nvmtl_event_signal(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, uint64_t value) {
    NSMutableArray *ready = [NSMutableArray new];
    [condition lock];
    if (value > *storage) *storage = value;
    value = *storage;
    for (NSArray *notification in notifications)
        if ([notification[1] unsignedLongLongValue] <= value) [ready addObject:notification];
    [notifications removeObjectsInArray:ready];
    [condition broadcast]; [condition unlock];
    for (NSArray *notification in ready) {
        MTLSharedEventListener *listener = notification[0];
        MTLSharedEventNotificationBlock block = notification[2];
        dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
    }
    nvmtl_pump_buffers();
}
static void nvmtl_event_notify(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, MTLSharedEventListener *listener,
                              uint64_t wanted, MTLSharedEventNotificationBlock block) {
    if (!listener || !block) return;
    [condition lock]; uint64_t value = *storage;
    if (value < wanted) [notifications addObject:@[listener, @(wanted), [block copy]]];
    [condition unlock];
    if (value >= wanted) dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
}
static BOOL nvmtl_event_wait(NSCondition *condition, uint64_t *storage, uint64_t wanted, uint64_t milliseconds) {
    NSDate *deadline = milliseconds == UINT64_MAX ? nil : [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
    [condition lock];
    while (*storage < wanted) {
        if (!milliseconds) break;
        if (deadline) { if (![condition waitUntilDate:deadline]) break; }
        else [condition wait];
    }
    BOOL done = *storage >= wanted; [condition unlock]; return done;
}
