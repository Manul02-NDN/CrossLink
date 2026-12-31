/*
 * lv_intercom_iem_shm.h — Sovereign Pure-C99 SeqLock + Lock-Free Ring SHM Contract
 * Bridge: LanVid Intercom (Talk to Stage / IFB / Partyline) -> CrossLink / ChronoIEM
 *
 * SPDX-License-Identifier: MIT
 * Zero third-party dependencies, zero GPU/video linkage, rt_alloc == 0.
 * POSIX SHM name length <= 30 chars ("/lv_ic_iem_v1", 13 chars).
 */
#ifndef LV_INTERCOM_IEM_SHM_H
#define LV_INTERCOM_IEM_SHM_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
#include <atomic>
#define LV_IC_ATOMIC_U32 std::atomic<uint32_t>
#define LV_IC_ATOMIC_U64 std::atomic<uint64_t>
#define LV_IC_LOAD_ACQ(p)   ((p)->load(std::memory_order_acquire))
#define LV_IC_LOAD_RLX(p)   ((p)->load(std::memory_order_relaxed))
#define LV_IC_STORE_REL(p,v) ((p)->store((v), std::memory_order_release))
#define LV_IC_STORE_RLX(p,v) ((p)->store((v), std::memory_order_relaxed))
extern "C" {
#else
#include <stdatomic.h>
#define LV_IC_ATOMIC_U32 _Atomic uint32_t
#define LV_IC_ATOMIC_U64 _Atomic uint64_t
#define LV_IC_LOAD_ACQ(p)   atomic_load_explicit((p), memory_order_acquire)
#define LV_IC_LOAD_RLX(p)   atomic_load_explicit((p), memory_order_relaxed)
#define LV_IC_STORE_REL(p,v) atomic_store_explicit((p), (v), memory_order_release)
#define LV_IC_STORE_RLX(p,v) atomic_store_explicit((p), (v), memory_order_relaxed)
#endif

#define LV_IC_IEM_SHM_NAME_WIN   "Local\\LanVidIntercomIem_v1"
#define LV_IC_IEM_SHM_NAME_POSIX "/lv_ic_iem_v1"

#define LV_IC_IEM_MAGIC          0x49434D31u /* "ICM1" */
#define LV_IC_IEM_VERSION        1u
#define LV_IC_IEM_MAX_BUSES      16u
#define LV_IC_IEM_RING_FRAMES    2048u /* power of two; ~42.7 ms @ 48 kHz */
#define LV_IC_IEM_RING_MASK      (LV_IC_IEM_RING_FRAMES - 1u)
#define LV_IC_IEM_STALE_NS       1500000000ULL /* 1.5 s heartbeat timeout */

/* Bus routing flags */
#define LV_IC_BUS_TALK_TO_STAGE  (1u << 0)
#define LV_IC_BUS_IFB            (1u << 1)
#define LV_IC_BUS_PARTYLINE      (1u << 2)

typedef struct LvIntercomIemMeta {
    uint64_t heartbeat_ns;
    uint32_t sample_rate;          /* default 48000 */
    uint32_t active_flags;         /* bitmask of LV_IC_BUS_* */
    uint32_t stage_bus_mask;       /* bit i -> ChronoIEM stereo bus i (0..15) */
    uint32_t ifb_bus_mask;         /* bit i -> addressable IFB bus i (0..15) */
    uint32_t partyline_bus_mask;   /* bit i -> partyline bus i (0..15) */
    int32_t  duck_db_tenths;       /* default -140 (-14.0 dB) */
    uint32_t attack_ms;            /* default 8 ms */
    uint32_t release_ms;           /* default 180 ms */
    uint32_t forbid_pgm_rf64_bleed;/* MUST remain 1: never mix into PGM/RF64 */
    uint32_t reserved[3];
} LvIntercomIemMeta;

typedef struct LvIntercomIemShm {
    uint32_t         magic;
    uint32_t         version;
    LV_IC_ATOMIC_U32 meta_seq;     /* even = stable, odd = writer active */
    LV_IC_ATOMIC_U32 write_pos;    /* monotonic mono sample counter */
    LvIntercomIemMeta meta;
    float            ring_mono[LV_IC_IEM_RING_FRAMES];
} LvIntercomIemShm;

static inline void lv_ic_iem_init(LvIntercomIemShm* shm, uint32_t sample_rate) {
    if (!shm) return;
    memset((void*)shm, 0, sizeof(*shm));
    shm->magic = LV_IC_IEM_MAGIC;
    shm->version = LV_IC_IEM_VERSION;
    LV_IC_STORE_RLX(&shm->meta_seq, 0u);
    LV_IC_STORE_RLX(&shm->write_pos, 0u);
    shm->meta.sample_rate = sample_rate ? sample_rate : 48000u;
    shm->meta.duck_db_tenths = -140;
    shm->meta.attack_ms = 8u;
    shm->meta.release_ms = 180u;
    shm->meta.forbid_pgm_rf64_bleed = 1u;
}

static inline void lv_ic_iem_publish_meta(LvIntercomIemShm* shm, const LvIntercomIemMeta* m) {
    if (!shm || !m) return;
    uint32_t s = LV_IC_LOAD_RLX(&shm->meta_seq);
    LV_IC_STORE_REL(&shm->meta_seq, s + 1u);
    shm->meta = *m;
    shm->meta.forbid_pgm_rf64_bleed = 1u;
    LV_IC_STORE_REL(&shm->meta_seq, s + 2u);
}

static inline int lv_ic_iem_read_meta(const LvIntercomIemShm* shm, LvIntercomIemMeta* out) {
    if (!shm || !out) return 0;
    if (shm->magic != LV_IC_IEM_MAGIC || shm->version != LV_IC_IEM_VERSION) return 0;
    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s0 = LV_IC_LOAD_ACQ(&shm->meta_seq);
        if (s0 & 1u) continue;
        LvIntercomIemMeta tmp = shm->meta;
        uint32_t s1 = LV_IC_LOAD_ACQ(&shm->meta_seq);
        if (s0 == s1) {
            *out = tmp;
            return 1;
        }
    }
    return 0;
}

/* Lock-free mono talkback ring push (rt_alloc == 0) */
static inline void lv_ic_iem_push_mono(LvIntercomIemShm* shm, const float* samples, uint32_t count) {
    if (!shm || !samples || count == 0u) return;
    uint32_t wp = LV_IC_LOAD_RLX(&shm->write_pos);
    for (uint32_t i = 0; i < count; ++i) {
        shm->ring_mono[(wp + i) & LV_IC_IEM_RING_MASK] = samples[i];
    }
    LV_IC_STORE_REL(&shm->write_pos, wp + count);
}

/* Lock-free mono talkback ring read into consumer's local cursor (rt_alloc == 0) */
static inline uint32_t lv_ic_iem_pop_mono(const LvIntercomIemShm* shm, uint32_t* read_cursor, float* out, uint32_t count) {
    if (!shm || !read_cursor || !out || count == 0u) return 0u;
    uint32_t wp = LV_IC_LOAD_ACQ(&shm->write_pos);
    uint32_t rp = *read_cursor;
    uint32_t avail = wp - rp;
    if (avail > LV_IC_IEM_RING_FRAMES) {
        rp = wp - (count < LV_IC_IEM_RING_FRAMES ? count : LV_IC_IEM_RING_FRAMES);
        avail = wp - rp;
    }
    uint32_t n = avail < count ? avail : count;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = shm->ring_mono[(rp + i) & LV_IC_IEM_RING_MASK];
    }
    for (uint32_t i = n; i < count; ++i) {
        out[i] = 0.0f;
    }
    *read_cursor = rp + n;
    return n;
}

#ifdef __cplusplus
}
#endif
#endif /* LV_INTERCOM_IEM_SHM_H */
