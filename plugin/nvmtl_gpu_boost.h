/* Power-saving WindowServer adaptive GPU boost: keeps P8 (~6W) at idle while
 * eliminating P8->P0 ramp stalls during interactive input or heavy desktop animations. */
#ifndef NVMTL_GPU_BOOST_H
#define NVMTL_GPU_BOOST_H

#include <stdbool.h>
#include <stdint.h>

#define NVMTL_BOOST_HID_POLL_NS     UINT64_C(32000000)   /* 32 ms HID poll cadence */
#define NVMTL_BOOST_RECENT_INPUT_NS UINT64_C(100000000)  /* 100 ms active input window */
#define NVMTL_BOOST_RENEW_NS        UINT64_C(1000000000) /* renew 2s P0 lease every 1.0s while heavy */
#define NVMTL_BOOST_LEASE_NS        UINT64_C(1000000000) /* 1s HID edge rearm */
#define NVMTL_BOOST_WIN_NS          UINT64_C(50000000)   /* 50 ms encoder accumulation window */
#define NVMTL_BOOST_HEAVY_ENC       60u                  /* >= 60 encoders in one CB (catches CA 64-enc Stage Manager batches) */
#define NVMTL_BOOST_WIN_ENC         160u                 /* >= 160 encoders in 50ms (normal 60Hz idle/UI <= 75) */

struct nvmtl_gpu_boost {
    uint64_t last_sample_ns, lease_until_ns;
    uint64_t win_start_ns;
    uint32_t win_enc;
    bool recent_input;
};

static inline bool
nvmtl_boost_poll_hid(const struct nvmtl_gpu_boost *s, uint64_t now)
{
    return !s->last_sample_ns || now - s->last_sample_ns >= NVMTL_BOOST_HID_POLL_NS;
}

static inline bool
nvmtl_boost_note_hid(struct nvmtl_gpu_boost *s, uint64_t now, uint64_t idle_ns)
{
    const bool recent = idle_ns < NVMTL_BOOST_RECENT_INPUT_NS;
    /* Edge-triggered HID ramp-up hint: boosts once when user resumes interaction,
     * then lets light UI drop back to P8 while heavy animations renew via note_work. */
    const bool starting = recent && (!s->recent_input || now - s->last_sample_ns >= NVMTL_BOOST_LEASE_NS);
    s->recent_input = recent;
    s->last_sample_ns = now;
    if (!starting || now < s->lease_until_ns)
        return false;
    s->lease_until_ns = now + NVMTL_BOOST_LEASE_NS;
    return true;
}

static inline bool
nvmtl_boost_note_work(struct nvmtl_gpu_boost *s, uint64_t now, uint32_t nenc)
{
    if (!nenc) return false;
    if (!s->win_start_ns || now - s->win_start_ns > NVMTL_BOOST_WIN_NS) {
        s->win_start_ns = now;
        s->win_enc = nenc;
    } else {
        s->win_enc += nenc;
    }
    if (nenc < NVMTL_BOOST_HEAVY_ENC && s->win_enc < NVMTL_BOOST_WIN_ENC)
        return false;
    if (now < s->lease_until_ns)
        return false;
    s->lease_until_ns = now + NVMTL_BOOST_RENEW_NS;
    return true;
}

#endif
