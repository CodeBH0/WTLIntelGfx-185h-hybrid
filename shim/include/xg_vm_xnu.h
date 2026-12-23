/*
 * XeGfx vm: the IOKit half of the FreeBSD VM shim (shim/src/xnu/xg_vm.cpp), with plain C types so both the FreeBSD
 * side and the XNU side can include it. Every handle owns IOKit objects and is freed with xg_vm_x_release().
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#ifndef _XG_VM_XNU_H_
#define _XG_VM_XNU_H_
#ifdef __cplusplus
extern "C" {
#endif

typedef struct xg_vm_xmem *xg_vm_xmem_t;

/* cache modes, translated from VM_MEMATTR_* on the FreeBSD side */
#define	XG_VM_CACHE_DEFAULT	0	/* IOKit default: WB for RAM, UC for device memory */
#define	XG_VM_CACHE_WB		1
#define	XG_VM_CACHE_WC		2
#define	XG_VM_CACHE_UC		3
#define	XG_VM_CACHE_WT		4

/* wired, physically contiguous RAM below physmask (its low zero bits give the alignment) */
xg_vm_xmem_t xg_vm_x_alloc(unsigned long long size, unsigned long long physmask, int cache, void **kva,
    unsigned long long *pa);
/* wired, non-contiguous RAM (page-aligned size); fills up to max_segs (pa, npages) runs; released by xg_vm_x_release */
xg_vm_xmem_t xg_vm_x_alloc_nc(unsigned long long size, int cache, void **kva,
    unsigned long long *seg_pa, unsigned int *seg_npages, unsigned int max_segs, unsigned int *out_nsegs);
/* kernel mapping of a physical range (device memory or RAM) */
xg_vm_xmem_t xg_vm_x_map_phys(unsigned long long pa, unsigned long long size, int cache, void **kva);
/* kernel VA reserved by a pageable buffer mapping, filled later by xg_vm_x_map_at() */
xg_vm_xmem_t xg_vm_x_reserve(unsigned long long size, void **kva);
/* map n pages (physical addresses pa[]) over va, which lies inside the reservation resv */
xg_vm_xmem_t xg_vm_x_map_at(xg_vm_xmem_t resv, void *va, const unsigned long long *pa, unsigned int n, int cache);
/* put the reservation's own backing back over [va, va + size) */
int xg_vm_x_unmap_at(xg_vm_xmem_t resv, void *va, unsigned long long size);
/* Fixed 8-page, default-cache shmem backing only. */
xg_vm_xmem_t xg_shreuse_take(void **kva, unsigned long long *pa);
int xg_shreuse_put(xg_vm_xmem_t xm, void *kva, unsigned long long pa);
/* Fixed 256-page (1 MiB), default-cache non-contiguous shmem backing recycle pool. */
int xg_ncreuse_enabled(void);
void *xg_ncreuse_meta_alloc(unsigned int nsegs, unsigned long long **pa_out, unsigned int **np_out);
void xg_ncreuse_meta_free(void *meta, unsigned int nsegs);
xg_vm_xmem_t xg_ncreuse_take(unsigned int npages, void **kva, void **meta_out,
    unsigned long long **pa_out, unsigned int **np_out, unsigned int *nsegs_out);
int xg_ncreuse_put(xg_vm_xmem_t xm, void *kva, void *meta, unsigned int nsegs, unsigned int npages);
void xg_vm_x_release(xg_vm_xmem_t xm);
/* wire npages of the calling process from uaddr (page aligned); pa[] gets each page; released by xg_vm_x_release */
xg_vm_xmem_t xg_vm_x_hold_user(unsigned long long uaddr, unsigned int npages, int writable, unsigned long long *pa);
/* map n physical ranges, in order, into the kernel at an address IOKit picks; *kva gets it */
xg_vm_xmem_t xg_vm_x_map_kernel(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    void **kva);
/* map n physical ranges, in order, into the calling process (writable or read-only); *uaddr gets the address */
xg_vm_xmem_t xg_vm_x_map_user(const unsigned long long *pa, const unsigned long long *len, unsigned int n, int cache,
    int writable, unsigned long long *uaddr);

/* physical address behind a wired kernel VA, 0 when none; may block (it wires the page for the lookup) */
unsigned long long xg_vm_x_kextract(const void *va);
unsigned long long xg_vm_x_memsize(void);
/* write back and invalidate CPU caches for a kernel range */
void xg_vm_x_flush(void *va, unsigned long long len);

#ifdef __cplusplus
}
#endif
#endif
