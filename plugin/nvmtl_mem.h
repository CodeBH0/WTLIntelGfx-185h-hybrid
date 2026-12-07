/* nvmtl_mem.h - every VkDeviceMemory this process allocates, with its base GPU address, for a fault report.

   NVK maps a device memory once: a buffer bound at offset 0 answers the memory's base address, and an image bound at
   offset O lives at base + O. So a fault address resolves to a memory (which kind of allocation, how large, created
   and died when) and, through the image binds recorded, to the image at that offset - the part the buffer registry
   cannot see. Pure over its own state; tools/test_slots.c proves it. */
#ifndef NVMTL_MEM_H
#define NVMTL_MEM_H
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct { const void *mem; uint64_t base, size, seq, died; uint32_t type, chain; char kind[40]; } nvmtl_mm_entry;
enum { NVMTL_MM_BUCKETS = 16384 };
typedef struct { nvmtl_mm_entry *e; uint32_t n, cap; uint64_t live, unbased; uint32_t heads[NVMTL_MM_BUCKETS]; } nvmtl_mm_state;
static inline uint32_t nvmtl_mm_bucket(const void *mem)
{
    uint64_t key = (uint64_t)(uintptr_t)mem;
    key ^= key >> 33; key *= UINT64_C(0xff51afd7ed558ccd); key ^= key >> 33;
    return (uint32_t)key & (NVMTL_MM_BUCKETS - 1);
}
typedef struct { const void *img, *mem; uint64_t off; } nvmtl_mb_entry;
enum { NVMTL_MB_N = 4096 };
typedef struct { nvmtl_mb_entry e[NVMTL_MB_N]; uint32_t n; } nvmtl_mb_state;   /* the last image binds: image -> memory + offset */

/* "ALIVE" or "DIED at seq N" */
static inline const char *nvmtl_mm_liveness(uint64_t died, char *buf, size_t cap) { if (died) snprintf(buf, cap, "DIED at seq %llu", (unsigned long long)died); else snprintf(buf, cap, "ALIVE"); return buf; }
/* The allocation history is append-only too, and a compositor grew it to 352 MiB in 14 hours. Past the cap, drop the
   oldest DEAD records and keep every live one: an address resolves to the memory that holds it now or held it recently. */
enum { NVMTL_MM_MAX = 65536, NVMTL_MM_KEEP = NVMTL_MM_MAX / 2 };
static inline void nvmtl_mm_compact(nvmtl_mm_state *s)
{
    uint32_t budget = s->live < NVMTL_MM_KEEP ? (uint32_t)(NVMTL_MM_KEEP - s->live) : 0;
    for (uint32_t i = s->n; i-- > 0;) {
        nvmtl_mm_entry *e = &s->e[i];
        if (!e->died) continue;
        if (budget) budget--; else e->mem = NULL;   /* a record no add can produce: the marker the sweep drops */
    }
    uint32_t w = 0; uint64_t unbased = 0;
    memset(s->heads, 0, sizeof s->heads);
    for (uint32_t i = 0; i < s->n; i++) {          /* keep the order: the chain walks newest-first by construction */
        if (!s->e[i].mem) continue;
        if (w != i) s->e[w] = s->e[i];
        nvmtl_mm_entry *e = &s->e[w];
        if (!e->base) unbased++;                   /* the count describes the records that remain */
        const uint32_t b = nvmtl_mm_bucket(e->mem);
        e->chain = s->heads[b]; s->heads[b] = w + 1; w++;
    }
    s->n = w; s->unbased = unbased;
}
static inline uint32_t nvmtl_mm_add(nvmtl_mm_state *s, const void *mem, uint64_t base, uint64_t size, uint32_t type, const char *kind, uint64_t seq)
{
    if (!mem) return 0;
    if (s->n == s->cap) {
        if (s->cap >= NVMTL_MM_MAX) nvmtl_mm_compact(s);
        /* still full: every record is live, and a live memory must never be dropped to bound the table */
        if (s->n == s->cap) { const uint32_t cap = s->cap ? s->cap * 2 : 1024; nvmtl_mm_entry *e = (nvmtl_mm_entry *)realloc(s->e, (size_t)cap * sizeof *e); if (!e) return 0; s->e = e; s->cap = cap; }
    }
    nvmtl_mm_entry *e = &s->e[s->n++];
    e->mem = mem; e->base = base; e->size = size; e->type = type; e->seq = seq; e->died = 0; snprintf(e->kind, sizeof e->kind, "%s", kind ? kind : "?");
    { const uint32_t b = nvmtl_mm_bucket(mem); e->chain = s->heads[b]; s->heads[b] = s->n; }
    s->live++; if (!base) s->unbased++;
    return s->n;
}
/* the newest record of a memory handle, live or dead (handles are reused by the driver) */
static inline nvmtl_mm_entry *nvmtl_mm_by_mem(const nvmtl_mm_state *s, const void *mem)
{
    if (!mem) return NULL;
    for (uint32_t i = s->heads[nvmtl_mm_bucket(mem)]; i && i <= s->n; i = s->e[i - 1].chain)
        if (s->e[i - 1].mem == mem) return &s->e[i - 1];
    return NULL;
}
static inline void nvmtl_mm_died(nvmtl_mm_state *s, const void *mem, uint64_t seq)
{
    nvmtl_mm_entry *e = nvmtl_mm_by_mem(s, mem);
    if (e && !e->died) { e->died = seq ? seq : 1; s->live--; }
}
/* the newest memory, live or dead, whose base range held addr - or NULL: no memory this process mapped */
static inline const nvmtl_mm_entry *nvmtl_mm_at(const nvmtl_mm_state *s, uint64_t addr)
{
    for (uint32_t i = s->n; i-- > 0;) { const nvmtl_mm_entry *e = &s->e[i]; if (e->base && addr >= e->base && addr < e->base + e->size) return e; }
    return NULL;
}
static inline void nvmtl_mm_describe(const nvmtl_mm_state *s, uint64_t addr, char *line, size_t cap)
{
    const nvmtl_mm_entry *e = nvmtl_mm_at(s, addr);
    if (!e) { snprintf(line, cap, "0x%llx is in no memory this process ever mapped (%u memories, %llu without a base address)", (unsigned long long)addr, s->n, (unsigned long long)s->unbased); return; }
    char lv[40]; nvmtl_mm_liveness(e->died, lv, sizeof lv);
    snprintf(line, cap, "0x%llx = %s memory %p (base 0x%llx, size %llu, created seq %llu, %s) + offset %llu", (unsigned long long)addr, e->kind, e->mem,
             (unsigned long long)e->base, (unsigned long long)e->size, (unsigned long long)e->seq, lv, (unsigned long long)(addr - e->base));
}
static inline uint32_t nvmtl_mm_dump(const nvmtl_mm_state *s, FILE *f)
{
    for (uint32_t i = 0; i < s->n; i++) { const nvmtl_mm_entry *e = &s->e[i];
        fprintf(f, "memory %s mem %p base 0x%llx size %llu type %u seq %llu died %llu\n", e->kind, e->mem, (unsigned long long)e->base, (unsigned long long)e->size, e->type,
                (unsigned long long)e->seq, (unsigned long long)e->died); }
    return s->n;
}

static inline void nvmtl_mb_note(nvmtl_mb_state *s, const void *img, const void *mem, uint64_t off)
{
    nvmtl_mb_entry *e = &s->e[s->n % NVMTL_MB_N]; e->img = img; e->mem = mem; e->off = off; s->n++;
}
/* the newest bind of an image handle: its memory and offset; 0 when the ring no longer holds it */
static inline int nvmtl_mb_find(const nvmtl_mb_state *s, const void *img, const void **mem, uint64_t *off)
{
    const uint32_t n = s->n < NVMTL_MB_N ? s->n : NVMTL_MB_N;
    for (uint32_t k = 0; k < n; k++) { const nvmtl_mb_entry *e = &s->e[(s->n - 1 - k) % NVMTL_MB_N]; if (e->img == img) { *mem = e->mem; *off = e->off; return 1; } }
    return 0;
}
#endif
