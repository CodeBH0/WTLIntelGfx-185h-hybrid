/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * XeGfx: scatterlist tables are CPU-only metadata (never DMA'd by hardware).
 * LinuxKPI's sg_kmalloc(SG_MAX_SINGLE_ALLOC) calls __get_free_page() which on
 * XNU routes through kmem_alloc_contig() -> IOBufferMemoryDescriptor, costing
 * ~50 contiguous IOKit allocations + xg_vm_lock runs per 25 MiB userptr/shmem
 * surface. Route scatterlist chunk alloc/free through kmalloc()/kfree(), sized
 * to SG_MAX_SINGLE_ALLOC * sizeof(struct scatterlist) (4080 B; +16 B xg_hdr =
 * 4096 B, fitting inside the single-page slab and M_NOWAIT reserve class).
 */
#ifndef _XG_LINUX_SCATTERLIST_H_
#define _XG_LINUX_SCATTERLIST_H_

#include <sys/types.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/sf_buf.h>

#include <linux/err.h>
#include <linux/page.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/gfp.h>

#define __get_free_page(gfp) \
	((unsigned long)kmalloc(SG_MAX_SINGLE_ALLOC * sizeof(struct scatterlist), (gfp)))
#define free_page(p) kfree((void *)(p))
#include_next <linux/scatterlist.h>
#undef __get_free_page
#undef free_page

#endif
