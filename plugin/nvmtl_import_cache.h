/* nvmtl_import_cache.h - shared, short-lived imports of a surface's family VRAM,
   with retained IOSurfaceRef (0 IPC), cached vram_tag seed (0 IPC), cached monitor,
   and parked alias nvk_images (0 VkImage/VkImageView churn & 0 g_bl_gen thrash). */
#ifndef NVMTL_IMPORT_CACHE_H
#define NVMTL_IMPORT_CACHE_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define NVMTL_IC_SLOTS 1024
#define NVMTL_IC_BUCKETS 2048
#define NVMTL_IC_PAYLOAD 160
#define NVMTL_IC_IMG_PAYLOAD 176
#define NVMTL_IC_MAX_ALIAS 2

typedef struct {
    uint32_t w, h, vkf;
    int a8, stex;
    size_t row;
    unsigned char img[NVMTL_IC_IMG_PAYLOAD];
} nvmtl_ic_alias;

typedef struct {
    unsigned char payload[NVMTL_IC_PAYLOAD];
    void *surf;
    void *monitor;
    int alias_n;
    unsigned char alias_img[NVMTL_IC_MAX_ALIAS][NVMTL_IC_IMG_PAYLOAD];
} nvmtl_ic_gone;

typedef struct {
    uint32_t sid; int host; size_t need, alloc_size;
    void *surf;                         /* retained IOSurfaceRef; prevents kernel sid reuse while cached */
    void *monitor;                      /* retained NSObject* sync monitor for (sid, 0) */
    uint32_t vram_tag_seed;
    int vram_tag_valid;
    uintptr_t id;                       /* identity of the handle (its buffer pointer); 0 = slot free */
    unsigned char payload[NVMTL_IC_PAYLOAD];
    int alias_n;
    nvmtl_ic_alias alias[NVMTL_IC_MAX_ALIAS];
    int refs, stale; uint64_t idle_since;
} nvmtl_ic_slot;
typedef struct {
    nvmtl_ic_slot s[NVMTL_IC_SLOTS];
    size_t total_bytes;
    uint16_t sid_head[NVMTL_IC_BUCKETS];
    uint16_t sid_next[NVMTL_IC_SLOTS];
    uint16_t id_head[NVMTL_IC_BUCKETS];
    uint16_t id_next[NVMTL_IC_SLOTS];
    uint16_t free_next[NVMTL_IC_SLOTS];
    uint16_t free_head;
    uint16_t high_water;
} nvmtl_ic;

static inline uint32_t nvmtl_ic_sid_bucket(uint32_t sid)
{
    return (sid * 2654435761u) & (NVMTL_IC_BUCKETS - 1u);
}
static inline uint32_t nvmtl_ic_id_bucket(uintptr_t id)
{
    return ((uint32_t)((id >> 4) ^ (id >> 20)) * 2654435761u) & (NVMTL_IC_BUCKETS - 1u);
}
static inline void nvmtl_ic_link(nvmtl_ic *c, int slot)
{
    const uint16_t tag = (uint16_t)(slot + 1);
    const uint32_t sb = nvmtl_ic_sid_bucket(c->s[slot].sid);
    c->sid_next[slot] = c->sid_head[sb];
    c->sid_head[sb] = tag;
    const uint32_t ib = nvmtl_ic_id_bucket(c->s[slot].id);
    c->id_next[slot] = c->id_head[ib];
    c->id_head[ib] = tag;
}
static inline void nvmtl_ic_unlink(nvmtl_ic *c, int slot)
{
    const uint16_t tag = (uint16_t)(slot + 1);
    const uint32_t sb = nvmtl_ic_sid_bucket(c->s[slot].sid);
    uint16_t *p = &c->sid_head[sb];
    while (*p) {
        if (*p == tag) { *p = c->sid_next[slot]; break; }
        p = &c->sid_next[*p - 1];
    }
    c->sid_next[slot] = 0;
    const uint32_t ib = nvmtl_ic_id_bucket(c->s[slot].id);
    p = &c->id_head[ib];
    while (*p) {
        if (*p == tag) { *p = c->id_next[slot]; break; }
        p = &c->id_next[*p - 1];
    }
    c->id_next[slot] = 0;
}
static inline void nvmtl_ic_free_slot(nvmtl_ic *c, int slot)
{
    nvmtl_ic_unlink(c, slot);
    memset(&c->s[slot], 0, sizeof c->s[slot]);
    c->free_next[slot] = c->free_head;
    c->free_head = (uint16_t)(slot + 1);
}

static inline void nvmtl_ic_fill_gone(nvmtl_ic_gone *g, const nvmtl_ic_slot *e)
{
    memcpy(g->payload, e->payload, NVMTL_IC_PAYLOAD);
    g->surf = e->surf;
    g->monitor = e->monitor;
    g->alias_n = e->alias_n;
    for (int k = 0; k < e->alias_n && k < NVMTL_IC_MAX_ALIAS; k++)
        memcpy(g->alias_img[k], e->alias[k].img, NVMTL_IC_IMG_PAYLOAD);
}

static inline int nvmtl_ic_acquire(nvmtl_ic *c, uint32_t sid, size_t need, size_t alloc_size, void *payload, size_t n)
{
    for (uint16_t tag = c->sid_head[nvmtl_ic_sid_bucket(sid)]; tag; tag = c->sid_next[tag - 1]) {
        nvmtl_ic_slot *e = &c->s[tag - 1];
        if (!e->id || e->sid != sid || e->stale) continue;
        if (e->host || e->alloc_size != alloc_size || e->need < need) continue;
        e->refs++; memcpy(payload, e->payload, n < NVMTL_IC_PAYLOAD ? n : NVMTL_IC_PAYLOAD);
        return 1;
    }
    return 0;
}

static inline int nvmtl_ic_acquire_ex(nvmtl_ic *c, uint32_t sid, int host, size_t need, size_t alloc_size,
                                      uint32_t w, uint32_t h, uint32_t vkf, int a8, int stex, size_t row,
                                      void *payload, size_t n, void *img_out, size_t img_n, int *got_img,
                                      uint32_t seed, int *tag_ok, void **mon_out)
{
    *got_img = 0; *tag_ok = 0; if (mon_out) *mon_out = NULL;
    for (uint16_t tag = c->sid_head[nvmtl_ic_sid_bucket(sid)]; tag; tag = c->sid_next[tag - 1]) {
        nvmtl_ic_slot *e = &c->s[tag - 1];
        if (!e->id || e->sid != sid || e->stale) continue;
        if (e->host != host || e->alloc_size != alloc_size || e->need < need) continue;
        e->refs++;
        memcpy(payload, e->payload, n < NVMTL_IC_PAYLOAD ? n : NVMTL_IC_PAYLOAD);
        if (e->vram_tag_valid && e->vram_tag_seed == seed) *tag_ok = (e->vram_tag_valid == 1) ? 1 : -1;
        if (mon_out) *mon_out = e->monitor;
        if (img_out && img_n <= NVMTL_IC_IMG_PAYLOAD) {
            for (int k = e->alias_n; k-- > 0; ) {
                nvmtl_ic_alias *a = &e->alias[k];
                if (a->w == w && a->h == h && a->vkf == vkf && a->a8 == a8 && a->stex == stex && a->row == row) {
                    memcpy(img_out, a->img, img_n);
                    e->alias[k] = e->alias[--e->alias_n];
                    *got_img = 1;
                    break;
                }
            }
        }
        return 1;
    }
    return 0;
}

static inline void nvmtl_ic_set_tag(nvmtl_ic *c, uint32_t sid, uint32_t seed, int is_current)
{
    for (uint16_t tag = c->sid_head[nvmtl_ic_sid_bucket(sid)]; tag; tag = c->sid_next[tag - 1]) {
        nvmtl_ic_slot *e = &c->s[tag - 1];
        if (e->id && e->sid == sid && !e->stale) {
            e->vram_tag_seed = seed;
            e->vram_tag_valid = is_current ? 1 : 2;
        }
    }
}

static inline int nvmtl_ic_insert(nvmtl_ic *c, uint32_t sid, int host, size_t need, size_t alloc_size, void *surf, uintptr_t id,
                                  const void *payload, size_t n, nvmtl_ic_gone *evicted, uintptr_t *evicted_id)
{
    int slot = -1; *evicted_id = 0; memset(evicted, 0, sizeof *evicted);
    if (!id) return 0;
    if (c->free_head) {
        slot = (int)(c->free_head - 1);
        c->free_head = c->free_next[slot];
        c->free_next[slot] = 0;
    } else if (c->high_water < NVMTL_IC_SLOTS) {
        slot = (int)(c->high_water++);
    } else {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < NVMTL_IC_SLOTS; i++) if (!c->s[i].refs && c->s[i].idle_since < oldest) { oldest = c->s[i].idle_since; slot = i; }
        if (slot < 0) return 0;
        *evicted_id = c->s[slot].id;
        nvmtl_ic_fill_gone(evicted, &c->s[slot]);
        c->total_bytes = c->total_bytes >= c->s[slot].need ? c->total_bytes - c->s[slot].need : 0;
        nvmtl_ic_unlink(c, slot);
    }
    nvmtl_ic_slot *e = &c->s[slot];
    memset(e, 0, sizeof *e);
    e->sid = sid; e->host = host; e->need = need; e->alloc_size = alloc_size; e->surf = surf; e->id = id; e->refs = 1;
    memcpy(e->payload, payload, n < NVMTL_IC_PAYLOAD ? n : NVMTL_IC_PAYLOAD);
    c->total_bytes += need;
    nvmtl_ic_link(c, slot);
    return 1;
}

static inline void nvmtl_ic_set_monitor(nvmtl_ic *c, uintptr_t id, void *monitor)
{
    for (uint16_t tag = c->id_head[nvmtl_ic_id_bucket(id)]; tag; tag = c->id_next[tag - 1]) {
        if (c->s[tag - 1].id == id) { c->s[tag - 1].monitor = monitor; return; }
    }
}

static inline int nvmtl_ic_release_ex(nvmtl_ic *c, uintptr_t id, uint64_t now,
                                      uint32_t w, uint32_t h, uint32_t vkf, int a8, int stex, size_t row,
                                      const void *img_in, size_t img_n, int *parked_img, nvmtl_ic_gone *gone)
{
    memset(gone, 0, sizeof *gone);
    if (parked_img) *parked_img = 0;
    for (uint16_t tag = c->id_head[nvmtl_ic_id_bucket(id)]; tag; tag = c->id_next[tag - 1]) {
        const int i = (int)(tag - 1);
        nvmtl_ic_slot *e = &c->s[i];
        if (!e->id || e->id != id) continue;
        if (!e->stale && img_in && img_n <= NVMTL_IC_IMG_PAYLOAD && e->alias_n < NVMTL_IC_MAX_ALIAS) {
            nvmtl_ic_alias *a = &e->alias[e->alias_n++];
            a->w = w; a->h = h; a->vkf = vkf; a->a8 = a8; a->stex = stex; a->row = row;
            memcpy(a->img, img_in, img_n);
            if (parked_img) *parked_img = 1;
        }
        if (e->refs > 0) e->refs--;
        if (e->refs) return 1;
        e->idle_since = now;
        if (!e->stale) return 1;
        c->total_bytes = c->total_bytes >= e->need ? c->total_bytes - e->need : 0;
        nvmtl_ic_fill_gone(gone, e);
        nvmtl_ic_free_slot(c, i);
        return 2;
    }
    return 0;
}

static inline int nvmtl_ic_release(nvmtl_ic *c, uintptr_t id, uint64_t now, nvmtl_ic_gone *gone)
{
    return nvmtl_ic_release_ex(c, id, now, 0, 0, 0, 0, 0, 0, NULL, 0, NULL, gone);
}

static inline int nvmtl_ic_expire_tiered(nvmtl_ic *c, uint64_t now, uint64_t idle_ns,
                                         size_t small_bytes, uint64_t small_idle_ns,
                                         int all, nvmtl_ic_gone *out, int max)
{
    int n = 0;
    const int hw = (int)c->high_water;
    for (int i = 0; i < hw && n < max; i++) {
        nvmtl_ic_slot *e = &c->s[i];
        if (!e->id || e->refs) continue;
        const uint64_t ttl = (small_idle_ns && e->need < small_bytes) ? small_idle_ns : idle_ns;
        if (!(all || e->stale || (now >= e->idle_since && now - e->idle_since > ttl))) continue;
        c->total_bytes = c->total_bytes >= e->need ? c->total_bytes - e->need : 0;
        nvmtl_ic_fill_gone(&out[n++], e);
        nvmtl_ic_free_slot(c, i);
    }
    return n;
}

static inline int nvmtl_ic_expire(nvmtl_ic *c, uint64_t now, uint64_t idle_ns, int all, nvmtl_ic_gone *out, int max)
{
    return nvmtl_ic_expire_tiered(c, now, idle_ns, 0, 0, all, out, max);
}

static inline int nvmtl_ic_evict_budget(nvmtl_ic *c, size_t max_total_bytes, nvmtl_ic_gone *out, int max)
{
    int n = 0;
    const int hw = (int)c->high_water;
    while (c->total_bytes > max_total_bytes && n < max) {
        int pick = -1;
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < hw; i++) {
            nvmtl_ic_slot *e = &c->s[i];
            if (!e->id || e->refs) continue;
            if (e->stale) { pick = i; break; }
            if (e->idle_since < oldest) { oldest = e->idle_since; pick = i; }
        }
        if (pick < 0) break;
        nvmtl_ic_slot *e = &c->s[pick];
        c->total_bytes = c->total_bytes >= e->need ? c->total_bytes - e->need : 0;
        nvmtl_ic_fill_gone(&out[n++], e);
        nvmtl_ic_free_slot(c, pick);
    }
    return n;
}
#endif
