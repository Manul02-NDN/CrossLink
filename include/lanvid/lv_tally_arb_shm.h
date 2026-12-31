/*
 * LanVid Cross-Process Tally Arbitration Shared Memory Contract
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT
 *
 * Standalone pure-C99 / C++20 SeqLock shared-memory header.
 * Zero GPL headers, zero third-party dependencies.
 * POSIX SHM name: "/LanVidTallyArb_v1" (17 chars <= 30)
 * Win32 SHM name: "Local\\LanVidTallyArb_v1"
 */

#ifndef LANVID_TALLY_ARB_SHM_H
#define LANVID_TALLY_ARB_SHM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <intrin.h>
#else
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#if defined(__cplusplus)
#  define LV_TALLY_INLINE inline
#  define LV_TALLY_STATIC_ASSERT(cond, name) static_assert((cond), #name)
extern "C" {
#else
#  if defined(_MSC_VER)
#    define LV_TALLY_INLINE static __inline
#  elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#    define LV_TALLY_INLINE static inline
#  else
#    define LV_TALLY_INLINE static
#  endif
#  if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#    define LV_TALLY_STATIC_ASSERT(cond, name) _Static_assert((cond), #name)
#  else
#    define LV_TALLY_STATIC_ASSERT(cond, name) typedef char lv_tally_sa_##name[(cond) ? 1 : -1]
#  endif
#endif

/* ---- Constants & Identifiers ---- */

#define LV_TALLY_SHM_NAME               "LanVidTallyArb_v1"
#define LV_TALLY_SHM_NAME_WIN           "Local\\LanVidTallyArb_v1"
#define LV_TALLY_SHM_NAME_POSIX         "/LanVidTallyArb_v1"

#define LV_TALLY_ARB_MAGIC              0x31564252414C544CULL /* "LTLARBV1" */
#define LV_TALLY_ARB_VERSION            3u
#define LV_TALLY_MAX_STREAMS            32u
#define LV_TALLY_VCAM_FLAG_OBS_ONLY     0x80u /* Bit7 on CTRL_VCAM: pulled ONLY by obs64.exe */
#define LV_TALLY_REC_SYNC_FLAG          0x40u /* Optional REC trigger bit */

#define LV_PROFILE_STAGE_ULL            0u /* Live Stage / IMAG (<= 20 ms, zero lookahead) */
#define LV_PROFILE_BROADCAST_HQ         1u /* Broadcast HQ (<= 100 ms, 1-frame lookahead + Micro-ARQ + FP16 post) */

#define LV_TALLY_STALE_TIMEOUT_NS       1500000000ULL /* 1500 ms */
#define LV_TALLY_VCAM_PULL_TIMEOUT_NS    600000000ULL /*  600 ms */
#define LV_TALLY_CAMERA_WATCHDOG_NS     3000000000ULL /* 3000 ms */
#define LV_TALLY_PGM_TO_PVW_HOLDOFF_NS   400000000ULL /*  400 ms */
#define LV_TALLY_ANCHOR_COOLDOWN_NS      500000000ULL /*  500 ms */

typedef enum LvTallyState {
    LV_TALLY_STANDBY = 0,
    LV_TALLY_PREVIEW = 1,
    LV_TALLY_PROGRAM = 2
} LvTallyState;

typedef enum LvTallyControllerId {
    LV_TALLY_CTRL_OBS      = 0,
    LV_TALLY_CTRL_MONITOR  = 1,
    LV_TALLY_CTRL_INTERCOM = 2,
    LV_TALLY_CTRL_MANUAL   = 3,
    LV_TALLY_CTRL_VCAM     = 4,
    LV_TALLY_CTRL_COUNT    = 5
} LvTallyControllerId;

/* ---- Shared Memory Layout ---- */

typedef struct LvTallyStreamSlot {
    uint32_t stream_id;
    uint32_t slot_idx;
} LvTallyStreamSlot;

typedef struct LvTallyControllerSlot {
    uint64_t epoch;
    uint64_t heartbeat_ns;
    uint32_t pid;
    uint32_t reserved;
    uint8_t  stream_tally[LV_TALLY_MAX_STREAMS]; /* 0=STANDBY, 1=PREVIEW, 2=PROGRAM (+ VCAM flags) */
} LvTallyControllerSlot;

typedef struct LvTallyArbShm {
    uint64_t              magic;
    uint32_t              version;
    uint32_t              struct_size;
    uint64_t              seq; /* SeqLock: odd while writing, even when stable */
    uint32_t              stream_count;
    uint32_t              reserved;
    LvTallyStreamSlot     streams[LV_TALLY_MAX_STREAMS];
    LvTallyControllerSlot controllers[LV_TALLY_CTRL_COUNT];
    /* v3 Auto A/V Lip-Sync telemetry (per-slot effective glass/network/post video delay in us) */
    uint64_t              video_delay_heartbeat_ns;
    uint32_t              effective_video_delay_us[LV_TALLY_MAX_STREAMS];
    uint8_t               video_profile_mode[LV_TALLY_MAX_STREAMS]; /* 0=STAGE_ULL, 1=BROADCAST_HQ */
} LvTallyArbShm;

LV_TALLY_STATIC_ASSERT(sizeof(LvTallyStreamSlot)     == 8u,   lv_tally_stream_slot_8b);
LV_TALLY_STATIC_ASSERT(sizeof(LvTallyControllerSlot) == 56u,  lv_tally_controller_slot_56b);
LV_TALLY_STATIC_ASSERT(sizeof(LvTallyArbShm)         == 736u, lv_tally_arb_shm_736b);

/* ---- Atomic & SeqLock Primitives ---- */

LV_TALLY_INLINE void lv_tally_fence_acquire(void) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    MemoryBarrier();
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

LV_TALLY_INLINE void lv_tally_fence_release(void) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    MemoryBarrier();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

LV_TALLY_INLINE uint64_t lv_tally_atomic_load_u64_acq(const uint64_t* p) {
#if defined(_MSC_VER)
    uint64_t v = (uint64_t)__iso_volatile_load64((const volatile __int64*)p);
    _ReadWriteBarrier();
    return v;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

LV_TALLY_INLINE void lv_tally_atomic_store_u64_rel(uint64_t* p, uint64_t v) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    __iso_volatile_store64((volatile __int64*)p, (__int64)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

/* ---- Cross-Platform SHM Open / Create / Close ---- */

typedef struct LvTallyArbHandle {
    LvTallyArbShm* view;
    int            is_owner;
#if defined(_WIN32)
    HANDLE         map_handle;
#else
    int            fd;
#endif
} LvTallyArbHandle;

LV_TALLY_INLINE int lv_tally_arb_open(LvTallyArbHandle* h, int create_if_missing) {
    if (!h) return 0;
    memset(h, 0, sizeof(*h));
#if !defined(_WIN32)
    h->fd = -1;
#endif

#if defined(_WIN32)
    if (create_if_missing) {
        h->map_handle = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                           0, (DWORD)sizeof(LvTallyArbShm), LV_TALLY_SHM_NAME_WIN);
        if (!h->map_handle) return 0;
        h->is_owner = (GetLastError() != ERROR_ALREADY_EXISTS) ? 1 : 0;
    } else {
        h->map_handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, LV_TALLY_SHM_NAME_WIN);
        if (!h->map_handle) return 0;
    }
    h->view = (LvTallyArbShm*)MapViewOfFile(h->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LvTallyArbShm));
    if (!h->view) {
        CloseHandle(h->map_handle);
        h->map_handle = NULL;
        return 0;
    }
#elif defined(__ANDROID__)
    (void)create_if_missing;
    return 0;
#else
    {
        int flags = create_if_missing ? (O_RDWR | O_CREAT) : O_RDWR;
        h->fd = shm_open(LV_TALLY_SHM_NAME_POSIX, flags, 0666);
        if (h->fd < 0) return 0;
        if (create_if_missing) {
            struct stat st;
            if (fstat(h->fd, &st) == 0 && (size_t)st.st_size < sizeof(LvTallyArbShm)) {
                if (ftruncate(h->fd, (off_t)sizeof(LvTallyArbShm)) != 0) {
                    (void)close(h->fd);
                    h->fd = -1;
                    return 0;
                }
                h->is_owner = 1;
            }
        }
        {
            void* p = mmap(NULL, sizeof(LvTallyArbShm), PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
            if (p == MAP_FAILED) {
                (void)close(h->fd);
                h->fd = -1;
                return 0;
            }
            h->view = (LvTallyArbShm*)p;
        }
    }
#endif

    if (h->view->magic != LV_TALLY_ARB_MAGIC || h->view->version != LV_TALLY_ARB_VERSION) {
        if (create_if_missing) {
            memset((void*)h->view, 0, sizeof(LvTallyArbShm));
            h->view->magic = LV_TALLY_ARB_MAGIC;
            h->view->version = LV_TALLY_ARB_VERSION;
            h->view->struct_size = (uint32_t)sizeof(LvTallyArbShm);
            lv_tally_atomic_store_u64_rel(&h->view->seq, 2ULL);
        }
    }
    return 1;
}

LV_TALLY_INLINE void lv_tally_arb_close(LvTallyArbHandle* h) {
    if (!h) return;
#if defined(_WIN32)
    if (h->view) {
        UnmapViewOfFile(h->view);
        h->view = NULL;
    }
    if (h->map_handle) {
        CloseHandle(h->map_handle);
        h->map_handle = NULL;
    }
#else
    if (h->view) {
        (void)munmap(h->view, sizeof(LvTallyArbShm));
        h->view = NULL;
    }
    if (h->fd >= 0) {
        (void)close(h->fd);
        h->fd = -1;
    }
#endif
}

/* ---- SeqLock Snapshot Read & Controller Update ---- */

LV_TALLY_INLINE int lv_tally_arb_read_snapshot(const LvTallyArbShm* shm, LvTallyArbShm* out_snap) {
    uint32_t tries;
    if (!shm || !out_snap) return 0;
    for (tries = 0u; tries < 64u; ++tries) {
        uint64_t s0 = lv_tally_atomic_load_u64_acq(&shm->seq);
        if ((s0 & 1ULL) != 0ULL) {
            continue;
        }
        memcpy(out_snap, shm, sizeof(LvTallyArbShm));
        lv_tally_fence_acquire();
        {
            uint64_t s1 = lv_tally_atomic_load_u64_acq(&shm->seq);
            if (s0 == s1 && out_snap->magic == LV_TALLY_ARB_MAGIC && out_snap->version == LV_TALLY_ARB_VERSION) {
                return 1;
            }
        }
    }
    return 0;
}

LV_TALLY_INLINE void lv_tally_arb_write_controller(LvTallyArbShm* shm,
                                                   uint32_t ctrl_id,
                                                   uint64_t epoch,
                                                   uint64_t heartbeat_ns,
                                                   uint32_t pid,
                                                   const uint8_t tallies[LV_TALLY_MAX_STREAMS]) {
    uint64_t seq;
    if (!shm || ctrl_id >= LV_TALLY_CTRL_COUNT) return;
    seq = lv_tally_atomic_load_u64_acq(&shm->seq);
    if ((seq & 1ULL) != 0ULL) {
        ++seq;
    }
    lv_tally_atomic_store_u64_rel(&shm->seq, seq + 1ULL);
    lv_tally_fence_release();

    shm->controllers[ctrl_id].epoch = epoch;
    shm->controllers[ctrl_id].heartbeat_ns = heartbeat_ns;
    shm->controllers[ctrl_id].pid = pid;
    if (tallies) {
        memcpy(shm->controllers[ctrl_id].stream_tally, tallies, LV_TALLY_MAX_STREAMS);
    }

    lv_tally_fence_release();
    lv_tally_atomic_store_u64_rel(&shm->seq, seq + 2ULL);
}

LV_TALLY_INLINE void lv_tally_arb_write_video_delay(LvTallyArbShm* shm,
                                                    uint32_t slot_idx,
                                                    uint32_t delay_us,
                                                    uint8_t profile_mode,
                                                    uint64_t heartbeat_ns) {
    uint64_t seq;
    if (!shm || slot_idx >= LV_TALLY_MAX_STREAMS) return;
    seq = lv_tally_atomic_load_u64_acq(&shm->seq);
    if ((seq & 1ULL) != 0ULL) {
        ++seq;
    }
    lv_tally_atomic_store_u64_rel(&shm->seq, seq + 1ULL);
    lv_tally_fence_release();

    shm->effective_video_delay_us[slot_idx] = (delay_us > 120000u) ? 120000u : delay_us;
    shm->video_profile_mode[slot_idx] = (profile_mode != 0u) ? (uint8_t)LV_PROFILE_BROADCAST_HQ : (uint8_t)LV_PROFILE_STAGE_ULL;
    shm->video_delay_heartbeat_ns = heartbeat_ns;

    lv_tally_fence_release();
    lv_tally_atomic_store_u64_rel(&shm->seq, seq + 2ULL);
}

/* ---- Deterministic Multi-Controller Tally Resolver (OBS Supremacy) ---- */

LV_TALLY_INLINE int lv_tally_ctrl_is_fresh(const LvTallyControllerSlot* c, uint64_t now_ns) {
    if (!c || c->heartbeat_ns == 0ULL) return 0;
    if (now_ns <= c->heartbeat_ns) return 1;
    return ((now_ns - c->heartbeat_ns) <= LV_TALLY_STALE_TIMEOUT_NS) ? 1 : 0;
}

LV_TALLY_INLINE uint8_t lv_tally_clamp_state(uint8_t v) {
    return (v > (uint8_t)LV_TALLY_PROGRAM) ? (uint8_t)LV_TALLY_PROGRAM : v;
}

LV_TALLY_INLINE uint32_t lv_tally_arb_slot_for_stream(LvTallyArbShm* shm, uint32_t stream_id) {
    uint32_t i;
    if (!shm || stream_id == 0u) return 0u;
    for (i = 0u; i < LV_TALLY_MAX_STREAMS; ++i) {
        if (shm->streams[i].stream_id == stream_id) return i;
    }
    /* Prefer deterministic direct slot for small stream_id 1..32 if free */
    if (stream_id >= 1u && stream_id <= LV_TALLY_MAX_STREAMS && shm->streams[stream_id - 1u].stream_id == 0u) {
        uint32_t s = stream_id - 1u;
        shm->streams[s].stream_id = stream_id;
        shm->streams[s].slot_idx = s;
        if (s + 1u > shm->stream_count) shm->stream_count = s + 1u;
        return s;
    }
    for (i = 0u; i < LV_TALLY_MAX_STREAMS; ++i) {
        if (shm->streams[i].stream_id == 0u) {
            shm->streams[i].stream_id = stream_id;
            shm->streams[i].slot_idx = i;
            if (i + 1u > shm->stream_count) shm->stream_count = i + 1u;
            return i;
        }
    }
    return stream_id % LV_TALLY_MAX_STREAMS;
}

LV_TALLY_INLINE uint8_t lv_tally_arb_resolve_stream(const LvTallyArbShm* snap,
                                                    uint32_t slot_idx,
                                                    uint64_t now_ns) {
    int obs_fresh, mon_fresh, icm_fresh, man_fresh, vcam_fresh;
    uint8_t obs_v, mon_v, icm_v, man_v, vcam_raw, vcam_v;
    int vcam_obs_only;

    if (!snap || slot_idx >= LV_TALLY_MAX_STREAMS) {
        return (uint8_t)LV_TALLY_STANDBY;
    }

    obs_fresh  = lv_tally_ctrl_is_fresh(&snap->controllers[LV_TALLY_CTRL_OBS], now_ns);
    mon_fresh  = lv_tally_ctrl_is_fresh(&snap->controllers[LV_TALLY_CTRL_MONITOR], now_ns);
    icm_fresh  = lv_tally_ctrl_is_fresh(&snap->controllers[LV_TALLY_CTRL_INTERCOM], now_ns);
    man_fresh  = lv_tally_ctrl_is_fresh(&snap->controllers[LV_TALLY_CTRL_MANUAL], now_ns);
    vcam_fresh = lv_tally_ctrl_is_fresh(&snap->controllers[LV_TALLY_CTRL_VCAM], now_ns);

    obs_v = obs_fresh ? lv_tally_clamp_state((uint8_t)(snap->controllers[LV_TALLY_CTRL_OBS].stream_tally[slot_idx] & 0x03u)) : 0u;
    mon_v = mon_fresh ? lv_tally_clamp_state((uint8_t)(snap->controllers[LV_TALLY_CTRL_MONITOR].stream_tally[slot_idx] & 0x03u)) : 0u;
    icm_v = icm_fresh ? lv_tally_clamp_state((uint8_t)(snap->controllers[LV_TALLY_CTRL_INTERCOM].stream_tally[slot_idx] & 0x03u)) : 0u;
    man_v = man_fresh ? lv_tally_clamp_state((uint8_t)(snap->controllers[LV_TALLY_CTRL_MANUAL].stream_tally[slot_idx] & 0x03u)) : 0u;

    vcam_raw = vcam_fresh ? snap->controllers[LV_TALLY_CTRL_VCAM].stream_tally[slot_idx] : 0u;
    vcam_obs_only = ((vcam_raw & LV_TALLY_VCAM_FLAG_OBS_ONLY) != 0u) ? 1 : 0;
    /* External VCam pull (Zoom/Teams/Chrome/vMix) OR OBS without obs-lanvid plugin -> active VCam state (PROGRAM=2).
     * When pulled ONLY by obs64.exe while CTRL_OBS (obs_tally_bridge) is fresh, defer strictly to CTRL_OBS scene state! */
    vcam_v = (vcam_obs_only && obs_fresh) ? 0u : lv_tally_clamp_state((uint8_t)(vcam_raw & 0x03u));

    if (obs_fresh) {
        /* OBS Supremacy + External VCam On-Air: PGM is max(OBS, MANUAL, external VCAM); Monitor/Intercom cap at PVW(1). */
        uint8_t pgm_auth = (obs_v > man_v) ? obs_v : man_v;
        uint8_t other, other_pvw;
        if (vcam_v > pgm_auth) pgm_auth = vcam_v;
        other = (mon_v > icm_v) ? mon_v : icm_v;
        other_pvw = (other > (uint8_t)LV_TALLY_PREVIEW) ? (uint8_t)LV_TALLY_PREVIEW : other;
        return (pgm_auth > other_pvw) ? pgm_auth : other_pvw;
    }

    /* OBS offline/stale: deterministic max across fresh MANUAL, VCAM, MONITOR, INTERCOM */
    {
        uint8_t m = man_v;
        if (vcam_v > m) m = vcam_v;
        if (mon_v > m) m = mon_v;
        if (icm_v > m) m = icm_v;
        return m;
    }
}

LV_TALLY_INLINE uint32_t lv_tally_arb_resolve_pgm_video_delay_us(const LvTallyArbShm* snap,
                                                                 uint64_t now_ns) {
    uint32_t i;
    uint32_t max_pgm_us = 0u;
    uint32_t max_any_us = 0u;
    if (!snap || snap->video_delay_heartbeat_ns == 0ULL) return 0u;
    if (now_ns > snap->video_delay_heartbeat_ns &&
        (now_ns - snap->video_delay_heartbeat_ns) > LV_TALLY_STALE_TIMEOUT_NS) {
        return 0u;
    }
    for (i = 0u; i < LV_TALLY_MAX_STREAMS; ++i) {
        uint32_t d = snap->effective_video_delay_us[i];
        if (d > max_any_us) max_any_us = d;
        if (d > 0u && lv_tally_arb_resolve_stream(snap, i, now_ns) == (uint8_t)LV_TALLY_PROGRAM) {
            if (d > max_pgm_us) max_pgm_us = d;
        }
    }
    return (max_pgm_us > 0u) ? max_pgm_us : max_any_us;
}

/* ---- TX-Side Hysteresis & Watchdog State Machine ---- */

typedef struct LvTallyTxHysteresis {
    uint8_t  effective_tally;
    uint8_t  reserved[7];
    uint64_t demote_pending_since_ns;
    uint64_t last_anchor_ns;
} LvTallyTxHysteresis;

LV_TALLY_INLINE void lv_tally_tx_hysteresis_init(LvTallyTxHysteresis* st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

LV_TALLY_INLINE uint8_t lv_tally_tx_hysteresis_step(LvTallyTxHysteresis* st,
                                                    uint8_t raw_tally,
                                                    int has_rx_contact,
                                                    uint64_t last_rx_ns,
                                                    uint64_t now_ns,
                                                    uint32_t clean_ref_slots,
                                                    int* out_force_anchor) {
    uint8_t clamped = lv_tally_clamp_state(raw_tally);
    if (out_force_anchor) {
        *out_force_anchor = 0;
    }
    if (!st) {
        return (uint8_t)LV_TALLY_STANDBY;
    }

    /* Watchdog: > 3000 ms without RX contact -> safe STANDBY (on_air = 0) */
    if (!has_rx_contact || (now_ns > last_rx_ns && (now_ns - last_rx_ns) > LV_TALLY_CAMERA_WATCHDOG_NS)) {
        st->effective_tally = (uint8_t)LV_TALLY_STANDBY;
        st->demote_pending_since_ns = 0ULL;
        return (uint8_t)LV_TALLY_STANDBY;
    }

    /* Promotion to PGM: instant (0 ms), force anchor only if clean_ref_slots==0 or >= 500 ms cooldown */
    if (clamped == (uint8_t)LV_TALLY_PROGRAM) {
        st->demote_pending_since_ns = 0ULL;
        if (st->effective_tally != (uint8_t)LV_TALLY_PROGRAM) {
            if (clean_ref_slots == 0u || st->last_anchor_ns == 0ULL ||
                (now_ns >= st->last_anchor_ns && (now_ns - st->last_anchor_ns) >= LV_TALLY_ANCHOR_COOLDOWN_NS)) {
                if (out_force_anchor) {
                    *out_force_anchor = 1;
                }
                st->last_anchor_ns = now_ns;
            }
            st->effective_tally = (uint8_t)LV_TALLY_PROGRAM;
        }
        return (uint8_t)LV_TALLY_PROGRAM;
    }

    /* Demotion from PGM to PVW/STBY: hold PGM until non-PGM persists >= 400 ms */
    if (st->effective_tally == (uint8_t)LV_TALLY_PROGRAM) {
        if (st->demote_pending_since_ns == 0ULL) {
            st->demote_pending_since_ns = now_ns;
        }
        if (now_ns >= st->demote_pending_since_ns &&
            (now_ns - st->demote_pending_since_ns) >= LV_TALLY_PGM_TO_PVW_HOLDOFF_NS) {
            st->effective_tally = clamped;
            st->demote_pending_since_ns = 0ULL;
        }
        return st->effective_tally;
    }

    st->demote_pending_since_ns = 0ULL;
    st->effective_tally = clamped;
    return st->effective_tally;
}

#if defined(__cplusplus)
} /* extern "C" */
#endif

#endif /* LANVID_TALLY_ARB_SHM_H */
