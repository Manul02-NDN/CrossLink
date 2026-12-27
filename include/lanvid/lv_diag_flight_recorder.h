/*
 * LanVid / ChronoOS Sovereign Diagnostics Flight Recorder
 * Copyright (c) 2026 LanVid Project Contributors. Licensed under the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Self-contained, header-only C99 / C++20 real-time flight recorder:
 *   - 32-byte aligned LvDiagRecord ring buffer (8192 entries = 256 KiB)
 *   - 4096-byte atomic counter table (512 x uint64_t)
 *   - 4096-byte mmap header (total file size = 270,336 bytes / 264 KiB)
 *   - Hot-path: single relaxed atomic byte check when disabled;
 *     zero heap allocations (rt_alloc == 0), zero mutexes, zero syscalls
 *   - Transparent opt-in/opt-out policy via diagnostics_policy.ini
 *   - Crash BlackBox (Win32 SEH / POSIX sigaction) & UI-freeze (> 250 ms) detector
 *   - Background disk-quota rotator (<= 8 MiB, pinned to CPU 0-1 on Linux)
 *   - Privacy sanitizer & JSON (.lvdiag) report exporter
 */

#ifndef LANVID_DIAG_FLIGHT_RECORDER_H
#define LANVID_DIAG_FLIGHT_RECORDER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <intrin.h>
#  include <direct.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <pthread.h>
#  include <signal.h>
#  include <dirent.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#  if defined(__linux__)
#    include <sched.h>
#  endif
#endif

/* ---- Alignment & Static Assert Portability (C99 / C11 / C++20) ---- */

#if defined(__cplusplus)
#  define LV_DIAG_ALIGN32 alignas(32)
#  define LV_DIAG_STATIC_ASSERT(cond, name) static_assert((cond), #name)
#  define LV_DIAG_INLINE inline
#else
#  if defined(_MSC_VER)
#    define LV_DIAG_ALIGN32 __declspec(align(32))
#    define LV_DIAG_INLINE static __inline
#  elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#    define LV_DIAG_ALIGN32 _Alignas(32)
#    define LV_DIAG_INLINE static inline
#  elif defined(__GNUC__) || defined(__clang__)
#    define LV_DIAG_ALIGN32 __attribute__((aligned(32)))
#    define LV_DIAG_INLINE static inline
#  else
#    define LV_DIAG_ALIGN32
#    define LV_DIAG_INLINE static
#  endif
#  if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#    define LV_DIAG_STATIC_ASSERT(cond, name) _Static_assert((cond), #name)
#  else
#    define LV_DIAG_STATIC_ASSERT(cond, name) typedef char lv_diag_sa_##name[(cond) ? 1 : -1]
#  endif
#endif

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- Constants & Binary Format ---- */

#define LV_DIAG_MAGIC              0x47414944564C3031ULL /* "01LVDIAG" */
#define LV_DIAG_VERSION            1u
#define LV_DIAG_RING_CAPACITY      8192u
#define LV_DIAG_RING_MASK          8191u
#define LV_DIAG_HEADER_BYTES       4096u
#define LV_DIAG_COUNTERS_COUNT     512u
#define LV_DIAG_COUNTERS_BYTES     4096u
#define LV_DIAG_FILE_BYTES         270336u /* 4096 + 4096 + 8192 * 32 */
#define LV_DIAG_UI_FREEZE_NS       250000000ULL /* 250 ms */
#define LV_DIAG_DEFAULT_QUOTA_B    (8ULL * 1024ULL * 1024ULL) /* 8 MiB */
#define LV_DIAG_PATH_MAX           512u

/* ---- Domain & Event Enums ---- */

typedef enum LvDiagDomainId {
    LV_DIAG_DOM_NONE       = 0,
    LV_DIAG_DOM_AUDIO_RT   = 1,
    LV_DIAG_DOM_MATRIX     = 2,
    LV_DIAG_DOM_CFAB       = 3,
    LV_DIAG_DOM_TALLY      = 4,
    LV_DIAG_DOM_VIDEO_RX   = 5,
    LV_DIAG_DOM_VIDEO_TX   = 6,
    LV_DIAG_DOM_CHRONOSYNC = 7,
    LV_DIAG_DOM_GPU        = 8,
    LV_DIAG_DOM_UI         = 9,
    LV_DIAG_DOM_CRASH      = 10
} LvDiagDomainId;

typedef enum LvDiagEventId {
    LV_DIAG_EVT_NONE           = 0,
    LV_DIAG_EVT_XRUN           = 1,
    LV_DIAG_EVT_ASRC_DRIFT     = 2,
    LV_DIAG_EVT_LOOP_GUARD     = 3,
    LV_DIAG_EVT_TALLY_CHANGE   = 4,
    LV_DIAG_EVT_TALLY_WATCHDOG = 5,
    LV_DIAG_EVT_SYNC_HORIZON   = 6,
    LV_DIAG_EVT_GPU_STALL      = 7,
    LV_DIAG_EVT_UI_FREEZE      = 8,
    LV_DIAG_EVT_UDP_DROP       = 9,
    LV_DIAG_EVT_CRASH_SIGNAL   = 10,
    LV_DIAG_EVT_CLOCK_STEP     = 11,
    LV_DIAG_EVT_SHM_ATTACH     = 12,
    LV_DIAG_EVT_MATRIX_SWAP    = 13,
    LV_DIAG_EVT_LIFECYCLE      = 14
} LvDiagEventId;

typedef enum LvDiagCounterId {
    LV_DIAG_CTR_AUDIO_XRUNS          = 0,
    LV_DIAG_CTR_AUDIO_FRAMES         = 1,
    LV_DIAG_CTR_ASRC_ADJUSTS         = 2,
    LV_DIAG_CTR_LOOP_GUARD_TRIPS     = 3,
    LV_DIAG_CTR_MATRIX_SWAPS         = 4,
    LV_DIAG_CTR_CFAB_PKTS_RX         = 5,
    LV_DIAG_CTR_CFAB_PKTS_TX         = 6,
    LV_DIAG_CTR_CFAB_DROPS           = 7,
    LV_DIAG_CTR_TALLY_CHANGES        = 8,
    LV_DIAG_CTR_TALLY_WATCHDOGS      = 9,
    LV_DIAG_CTR_VIDEO_FRAMES_RX      = 10,
    LV_DIAG_CTR_VIDEO_FRAMES_TX      = 11,
    LV_DIAG_CTR_VIDEO_DROPS          = 12,
    LV_DIAG_CTR_UDP_DROPS            = 13,
    LV_DIAG_CTR_GPU_STALLS           = 14,
    LV_DIAG_CTR_UI_FREEZES           = 15,
    LV_DIAG_CTR_SYNC_HORIZON_UPDATES = 16,
    LV_DIAG_CTR_CRASHES              = 17,
    LV_DIAG_CTR_EVENTS_RECORDED      = 18,
    LV_DIAG_CTR_NAMED_COUNT          = 19
} LvDiagCounterId;

/* ---- Binary Layout Structs ---- */

#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4324) /* structure padded due to alignment specifier */
#endif

typedef struct LV_DIAG_ALIGN32 LvDiagRecord {
    uint64_t mono_ns;
    uint32_t thread_or_stream_id;
    uint16_t domain_id;
    uint16_t event_id;
    int64_t  arg0;
    int64_t  arg1;
} LvDiagRecord;

#if defined(_MSC_VER)
#  pragma warning(pop)
#endif

typedef struct LvDiagCounters {
    uint64_t values[LV_DIAG_COUNTERS_COUNT];
} LvDiagCounters;

typedef struct LvDiagMmapHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t header_size;
    uint64_t write_seq;
    uint64_t process_id;
    uint64_t start_mono_ns;
    uint64_t start_utc_sec;
    uint64_t crash_code;
    uint64_t crash_pc;
    uint64_t crash_thread_id;
    uint64_t ui_last_heartbeat_ns;
    uint64_t ui_freeze_count;
    uint64_t ui_heartbeat_active;
    char     app_name[64];
    char     app_version[32];
    char     os_cpu_summary[128];
    uint8_t  reserved[4096u - 320u];
} LvDiagMmapHeader;

typedef struct LvDiagMmapFile {
    LvDiagMmapHeader header;
    LvDiagCounters   counters;
    LvDiagRecord     ring[LV_DIAG_RING_CAPACITY];
} LvDiagMmapFile;

LV_DIAG_STATIC_ASSERT(sizeof(LvDiagRecord)     == 32u,     lv_diag_record_must_be_32_bytes);
LV_DIAG_STATIC_ASSERT(sizeof(LvDiagCounters)   == 4096u,   lv_diag_counters_must_be_4096_bytes);
LV_DIAG_STATIC_ASSERT(sizeof(LvDiagMmapHeader) == 4096u,   lv_diag_header_must_be_4096_bytes);
LV_DIAG_STATIC_ASSERT(sizeof(LvDiagMmapFile)   == 270336u, lv_diag_mmap_file_must_be_264kib);

/* ---- Process-Wide State Struct ---- */

typedef struct LvDiagGlobalState {
    volatile uint8_t  enabled_fast;
    volatile uint8_t  initialized;
    volatile uint8_t  consent_shown;
    volatile uint8_t  crash_handler_installed;
    volatile uint8_t  bg_thread_running;
    volatile uint8_t  bg_thread_stop;
    uint8_t           pad0[2];
    uint64_t          quota_bytes;
    uint64_t          qpc_freq;
    uint64_t          ui_last_reported_hb_ns;
    LvDiagMmapFile*   mmap_file;
    char              app_name[64];
    char              app_version[32];
    char              policy_path[LV_DIAG_PATH_MAX];
    char              storage_dir[LV_DIAG_PATH_MAX];
    char              active_ring_path[LV_DIAG_PATH_MAX];
#if defined(_WIN32)
    HANDLE            file_handle;
    HANDLE            map_handle;
    HANDLE            bg_thread;
    LPTOP_LEVEL_EXCEPTION_FILTER prev_seh_filter;
#else
    int               fd;
    pthread_t         bg_thread;
#endif
} LvDiagGlobalState;

#if defined(__cplusplus)
} /* extern "C" */
#endif

/* ---- Singleton Accessor (Multi-TU Safe in C++17/20, Static in C99) ---- */

#if defined(__cplusplus)
inline LvDiagGlobalState* lv_diag_state(void) noexcept {
    static LvDiagGlobalState s_state{};
    return &s_state;
}
#else
LV_DIAG_INLINE LvDiagGlobalState* lv_diag_state(void) {
    static LvDiagGlobalState s_state;
    return &s_state;
}
#endif

/* ---- Atomic Primitives (C99 + C++20, Zero External Deps) ---- */

LV_DIAG_INLINE uint8_t lv_diag_atomic_load_u8_relaxed(const volatile uint8_t* p) {
#if defined(_MSC_VER)
    return (uint8_t)__iso_volatile_load8((const volatile char*)p);
#else
    return __atomic_load_n((const uint8_t*)p, __ATOMIC_RELAXED);
#endif
}

LV_DIAG_INLINE void lv_diag_atomic_store_u8_release(volatile uint8_t* p, uint8_t v) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    __iso_volatile_store8((volatile char*)p, (char)v);
#else
    __atomic_store_n((uint8_t*)p, v, __ATOMIC_RELEASE);
#endif
}

LV_DIAG_INLINE uint64_t lv_diag_atomic_load_u64_relaxed(const uint64_t* p) {
#if defined(_MSC_VER)
    return (uint64_t)__iso_volatile_load64((const volatile __int64*)p);
#else
    return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}

LV_DIAG_INLINE void lv_diag_atomic_store_u64_relaxed(uint64_t* p, uint64_t v) {
#if defined(_MSC_VER)
    __iso_volatile_store64((volatile __int64*)p, (__int64)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
#endif
}

LV_DIAG_INLINE uint64_t lv_diag_atomic_fetch_add_u64(uint64_t* p, uint64_t delta) {
#if defined(_MSC_VER)
    return (uint64_t)_InterlockedExchangeAdd64((volatile LONG64*)p, (LONG64)delta);
#else
    return __atomic_fetch_add(p, delta, __ATOMIC_RELAXED);
#endif
}

/* ---- Monotonic Clock & Thread/Process IDs (Hot-Path Safe) ---- */

LV_DIAG_INLINE uint64_t lv_diag_mono_ns(void) {
#if defined(_WIN32)
    LvDiagGlobalState* st = lv_diag_state();
    LARGE_INTEGER cnt;
    uint64_t freq = st->qpc_freq;
    if (freq == 0ULL) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = (f.QuadPart > 0) ? (uint64_t)f.QuadPart : 10000000ULL;
        st->qpc_freq = freq;
    }
    QueryPerformanceCounter(&cnt);
    {
        uint64_t q = (cnt.QuadPart > 0) ? (uint64_t)cnt.QuadPart : 0ULL;
        uint64_t sec = q / freq;
        uint64_t rem = q % freq;
        return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
    }
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    return 0ULL;
#endif
}

LV_DIAG_INLINE uint64_t lv_diag_get_pid(void) {
#if defined(_WIN32)
    return (uint64_t)GetCurrentProcessId();
#else
    return (uint64_t)getpid();
#endif
}

LV_DIAG_INLINE uint32_t lv_diag_get_tid(void) {
#if defined(_WIN32)
    return (uint32_t)GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t tid = 0ULL;
    pthread_threadid_np(NULL, &tid);
    return (uint32_t)(tid & 0xFFFFFFFFULL);
#else
    return (uint32_t)((uintptr_t)pthread_self() & 0xFFFFFFFFULL);
#endif
}

/* ---- Hot-Path Recording API (rt_alloc == 0, Zero Mutex, Zero Syscalls) ---- */

LV_DIAG_INLINE int lv_diag_is_enabled_fast(void) {
    return (int)lv_diag_atomic_load_u8_relaxed(&lv_diag_state()->enabled_fast);
}

LV_DIAG_INLINE void lv_diag_record_at(uint64_t mono_ns,
                                      uint32_t thread_or_stream_id,
                                      uint16_t domain_id,
                                      uint16_t event_id,
                                      int64_t  arg0,
                                      int64_t  arg1) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f;
    uint64_t seq;
    LvDiagRecord* rec;

    if (!lv_diag_atomic_load_u8_relaxed(&st->enabled_fast)) {
        return;
    }
    f = st->mmap_file;
    if (!f) {
        return;
    }
    seq = lv_diag_atomic_fetch_add_u64(&f->header.write_seq, 1ULL);
    rec = &f->ring[seq & LV_DIAG_RING_MASK];
    rec->mono_ns = (mono_ns != 0ULL) ? mono_ns : lv_diag_mono_ns();
    rec->thread_or_stream_id = thread_or_stream_id;
    rec->domain_id = domain_id;
    rec->event_id = event_id;
    rec->arg0 = arg0;
    rec->arg1 = arg1;
}

LV_DIAG_INLINE void lv_diag_record(uint32_t thread_or_stream_id,
                                   uint16_t domain_id,
                                   uint16_t event_id,
                                   int64_t  arg0,
                                   int64_t  arg1) {
    if (!lv_diag_is_enabled_fast()) {
        return;
    }
    lv_diag_record_at(lv_diag_mono_ns(), thread_or_stream_id, domain_id, event_id, arg0, arg1);
}

LV_DIAG_INLINE void lv_diag_counter_add(uint32_t counter_id, uint64_t delta) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f;
    if (!lv_diag_atomic_load_u8_relaxed(&st->enabled_fast)) {
        return;
    }
    if (counter_id >= LV_DIAG_COUNTERS_COUNT) {
        return;
    }
    f = st->mmap_file;
    if (!f) {
        return;
    }
    (void)lv_diag_atomic_fetch_add_u64(&f->counters.values[counter_id], delta);
}

LV_DIAG_INLINE void lv_diag_counter_inc(uint32_t counter_id) {
    lv_diag_counter_add(counter_id, 1ULL);
}

#define LV_DIAG_RECORD_AT(ns, sid, dom, evt, a0, a1) \
    lv_diag_record_at((uint64_t)(ns), (uint32_t)(sid), (uint16_t)(dom), (uint16_t)(evt), (int64_t)(a0), (int64_t)(a1))

#define LV_DIAG_RECORD(sid, dom, evt, a0, a1) \
    lv_diag_record((uint32_t)(sid), (uint16_t)(dom), (uint16_t)(evt), (int64_t)(a0), (int64_t)(a1))

#define LV_DIAG_COUNTER_INC(ctr)       lv_diag_counter_inc((uint32_t)(ctr))
#define LV_DIAG_COUNTER_ADD(ctr, val)  lv_diag_counter_add((uint32_t)(ctr), (uint64_t)(val))

/* ---- String & Privacy Sanitizer Helpers ---- */

LV_DIAG_INLINE void lv_diag_str_copy(char* dst, size_t dst_cap, const char* src) {
    size_t i = 0;
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (src[i] != '\0' && (i + 1u) < dst_cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

LV_DIAG_INLINE char lv_diag_tolower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

LV_DIAG_INLINE int lv_diag_is_digit(char c) {
    return (c >= '0' && c <= '9');
}

LV_DIAG_INLINE int lv_diag_is_path_sep(char c) {
    return (c == '\\' || c == '/');
}

LV_DIAG_INLINE int lv_diag_is_token_delim(char c) {
    return (c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
            c == '"' || c == '\'' || c == ',' || c == ';' || c == '&' ||
            c == '}' || c == ']' || c == ')');
}

LV_DIAG_INLINE int lv_diag_strncasecmp_lit(const char* s, const char* lit, size_t n) {
    size_t i;
    for (i = 0; i < n; ++i) {
        if (s[i] == '\0') {
            return 0;
        }
        if (lv_diag_tolower_ascii(s[i]) != lv_diag_tolower_ascii(lit[i])) {
            return 0;
        }
    }
    return 1;
}

LV_DIAG_INLINE int lv_diag_parse_ipv4_octet(const char* s, size_t* out_len, int* out_val) {
    int val = 0;
    size_t len = 0;
    while (len < 3u && lv_diag_is_digit(s[len])) {
        val = val * 10 + (s[len] - '0');
        ++len;
    }
    if (len == 0u || val > 255) {
        return 0;
    }
    if (lv_diag_is_digit(s[len])) {
        return 0;
    }
    *out_len = len;
    *out_val = val;
    return 1;
}

LV_DIAG_INLINE int lv_diag_match_private_ipv4(const char* s,
                                              size_t* out_consumed,
                                              const char** out_replacement) {
    size_t l0 = 0, l1 = 0, l2 = 0, l3 = 0, pos = 0;
    int o0 = 0, o1 = 0, o2 = 0, o3 = 0;

    if (!lv_diag_parse_ipv4_octet(s + pos, &l0, &o0)) return 0;
    pos += l0;
    if (s[pos] != '.') return 0;
    ++pos;
    if (!lv_diag_parse_ipv4_octet(s + pos, &l1, &o1)) return 0;
    pos += l1;
    if (s[pos] != '.') return 0;
    ++pos;
    if (!lv_diag_parse_ipv4_octet(s + pos, &l2, &o2)) return 0;
    pos += l2;
    if (s[pos] != '.') return 0;
    ++pos;
    if (!lv_diag_parse_ipv4_octet(s + pos, &l3, &o3)) return 0;
    pos += l3;
    if (lv_diag_is_digit(s[pos]) || s[pos] == '.') return 0;

    if (o0 == 192 && o1 == 168) {
        *out_consumed = pos;
        *out_replacement = "192.168.x.REDACTED";
        return 1;
    }
    if (o0 == 10) {
        *out_consumed = pos;
        *out_replacement = "10.x.REDACTED";
        return 1;
    }
    if (o0 == 172 && o1 >= 16 && o1 <= 31) {
        *out_consumed = pos;
        *out_replacement = "172.x.REDACTED";
        return 1;
    }
    return 0;
}

LV_DIAG_INLINE void lv_diag_append_str(char* dst, size_t dst_cap, size_t* out_pos, const char* lit) {
    while (*lit != '\0' && (*out_pos + 1u) < dst_cap) {
        dst[(*out_pos)++] = *lit++;
    }
}

/*
 * Sanitizes text by scrubbing:
 *   - Windows/macOS/Linux user home directories -> <USER_HOME>
 *   - Local dev roots (C:\dev\, C:/dev/) -> <DEV_ROOT>/
 *   - Private RFC1918 IPv4 addresses -> 192.168.x.REDACTED / 10.x.REDACTED / 172.x.REDACTED
 *   - Bearer / token= / secret= / password= values -> <REDACTED>
 */
LV_DIAG_INLINE size_t lv_diag_sanitize_text(const char* src, char* dst, size_t dst_cap) {
    size_t i = 0;
    size_t out = 0;
    if (!dst || dst_cap == 0u) {
        return 0u;
    }
    if (!src) {
        dst[0] = '\0';
        return 0u;
    }

    while (src[i] != '\0' && (out + 1u) < dst_cap) {
        /* 1. Windows user home directory prefix (drive-colon-sep + "Users" + sep + account) */
        if (((src[i] >= 'A' && src[i] <= 'Z') || (src[i] >= 'a' && src[i] <= 'z')) &&
            src[i + 1u] == ':' && lv_diag_is_path_sep(src[i + 2u])) {
            if (lv_diag_strncasecmp_lit(src + i + 3u, "users", 5u) &&
                lv_diag_is_path_sep(src[i + 8u])) {
                size_t j = i + 9u;
                while (src[j] != '\0' && !lv_diag_is_path_sep(src[j]) && !lv_diag_is_token_delim(src[j])) {
                    ++j;
                }
                lv_diag_append_str(dst, dst_cap, &out, "<USER_HOME>");
                i = j;
                continue;
            }
            if (lv_diag_strncasecmp_lit(src + i + 3u, "dev", 3u) &&
                lv_diag_is_path_sep(src[i + 6u])) {
                lv_diag_append_str(dst, dst_cap, &out, "<DEV_ROOT>/");
                i += 7u;
                continue;
            }
        }

        /* 2. POSIX user home: /Users/<name> or /home/<name> */
        if (src[i] == '/' && (i == 0u || lv_diag_is_token_delim(src[i - 1u]) || src[i - 1u] == '=' || src[i - 1u] == ':')) {
            if (lv_diag_strncasecmp_lit(src + i, "/Users/", 7u)) {
                size_t j = i + 7u;
                while (src[j] != '\0' && src[j] != '/' && !lv_diag_is_token_delim(src[j])) {
                    ++j;
                }
                lv_diag_append_str(dst, dst_cap, &out, "<USER_HOME>");
                i = j;
                continue;
            }
            if (lv_diag_strncasecmp_lit(src + i, "/home/", 6u)) {
                size_t j = i + 6u;
                while (src[j] != '\0' && src[j] != '/' && !lv_diag_is_token_delim(src[j])) {
                    ++j;
                }
                lv_diag_append_str(dst, dst_cap, &out, "<USER_HOME>");
                i = j;
                continue;
            }
        }

        /* 3. Bearer <token> */
        if (lv_diag_strncasecmp_lit(src + i, "Bearer ", 7u) &&
            (i == 0u || lv_diag_is_token_delim(src[i - 1u]) || src[i - 1u] == ':' || src[i - 1u] == '=')) {
            size_t j = i + 7u;
            lv_diag_append_str(dst, dst_cap, &out, "Bearer <REDACTED>");
            while (src[j] != '\0' && !lv_diag_is_token_delim(src[j])) {
                ++j;
            }
            i = j;
            continue;
        }

        /* 4. token= / secret= / password= */
        {
            const char* kw = NULL;
            size_t kw_len = 0u;
            if (lv_diag_strncasecmp_lit(src + i, "token=", 6u)) {
                kw = "token="; kw_len = 6u;
            } else if (lv_diag_strncasecmp_lit(src + i, "secret=", 7u)) {
                kw = "secret="; kw_len = 7u;
            } else if (lv_diag_strncasecmp_lit(src + i, "password=", 9u)) {
                kw = "password="; kw_len = 9u;
            }
            if (kw != NULL && (i == 0u || lv_diag_is_token_delim(src[i - 1u]) || src[i - 1u] == '?')) {
                size_t j = i + kw_len;
                lv_diag_append_str(dst, dst_cap, &out, kw);
                lv_diag_append_str(dst, dst_cap, &out, "<REDACTED>");
                while (src[j] != '\0' && !lv_diag_is_token_delim(src[j])) {
                    ++j;
                }
                i = j;
                continue;
            }
        }

        /* 5. Private RFC1918 IPv4 */
        if (lv_diag_is_digit(src[i]) &&
            (i == 0u || (!lv_diag_is_digit(src[i - 1u]) && src[i - 1u] != '.'))) {
            size_t consumed = 0u;
            const char* repl = NULL;
            if (lv_diag_match_private_ipv4(src + i, &consumed, &repl)) {
                lv_diag_append_str(dst, dst_cap, &out, repl);
                i += consumed;
                continue;
            }
        }

        dst[out++] = src[i++];
    }

    dst[out] = '\0';
    return out;
}

/* ---- Platform Path & Directory Helpers ---- */

LV_DIAG_INLINE int lv_diag_file_exists(const char* path) {
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
#else
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode));
#endif
}

LV_DIAG_INLINE void lv_diag_mkdir_single(const char* dir) {
#if defined(_WIN32)
    (void)_mkdir(dir);
#else
    (void)mkdir(dir, 0755);
#endif
}

LV_DIAG_INLINE void lv_diag_mkdir_recursive(const char* path) {
    char buf[LV_DIAG_PATH_MAX];
    size_t len, i;
    if (!path || path[0] == '\0') {
        return;
    }
    lv_diag_str_copy(buf, sizeof(buf), path);
    len = strlen(buf);
    for (i = 1u; i < len; ++i) {
        if (buf[i] == '/' || buf[i] == '\\') {
            if (i == 2u && buf[1] == ':') {
                continue;
            }
            {
                char saved = buf[i];
                buf[i] = '\0';
                lv_diag_mkdir_single(buf);
                buf[i] = saved;
            }
        }
    }
    lv_diag_mkdir_single(buf);
}

LV_DIAG_INLINE void lv_diag_mkdir_parent(const char* file_path) {
    char buf[LV_DIAG_PATH_MAX];
    size_t len, i;
    if (!file_path) {
        return;
    }
    lv_diag_str_copy(buf, sizeof(buf), file_path);
    len = strlen(buf);
    for (i = len; i > 0u; --i) {
        if (buf[i - 1u] == '/' || buf[i - 1u] == '\\') {
            buf[i - 1u] = '\0';
            lv_diag_mkdir_recursive(buf);
            return;
        }
    }
}

LV_DIAG_INLINE void lv_diag_default_policy_path(char* out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
#if defined(_WIN32)
    {
        char env_buf[LV_DIAG_PATH_MAX];
        DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", env_buf, (DWORD)sizeof(env_buf));
        if (n > 0u && n < sizeof(env_buf)) {
            (void)snprintf(out, cap, "%s\\LanVid\\diagnostics_policy.ini", env_buf);
        } else {
            lv_diag_str_copy(out, cap, "diagnostics_policy.ini");
        }
    }
#elif defined(__APPLE__)
    {
        const char* home = getenv("HOME");
        if (home && home[0] != '\0') {
            (void)snprintf(out, cap, "%s/Library/Application Support/LanVid/diagnostics_policy.ini", home);
        } else {
            lv_diag_str_copy(out, cap, "/Library/Application Support/LanVid/diagnostics_policy.ini");
        }
    }
#else
    if (lv_diag_file_exists("/var/lib/chrono/diagnostics_policy.ini")) {
        lv_diag_str_copy(out, cap, "/var/lib/chrono/diagnostics_policy.ini");
    } else {
        const char* xdg = getenv("XDG_CONFIG_HOME");
        const char* home = getenv("HOME");
        if (xdg && xdg[0] != '\0') {
            (void)snprintf(out, cap, "%s/lanvid/diagnostics_policy.ini", xdg);
        } else if (home && home[0] != '\0') {
            (void)snprintf(out, cap, "%s/.config/lanvid/diagnostics_policy.ini", home);
        } else {
            lv_diag_str_copy(out, cap, "/etc/lanvid/diagnostics_policy.ini");
        }
    }
#endif
}

LV_DIAG_INLINE void lv_diag_default_storage_dir(char* out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
#if defined(_WIN32)
    {
        char env_buf[LV_DIAG_PATH_MAX];
        DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", env_buf, (DWORD)sizeof(env_buf));
        if (n > 0u && n < sizeof(env_buf)) {
            (void)snprintf(out, cap, "%s\\LanVid\\Diagnostics", env_buf);
        } else {
            lv_diag_str_copy(out, cap, "Diagnostics");
        }
    }
#elif defined(__APPLE__)
    {
        const char* home = getenv("HOME");
        if (home && home[0] != '\0') {
            (void)snprintf(out, cap, "%s/Library/Application Support/LanVid/Diagnostics", home);
        } else {
            lv_diag_str_copy(out, cap, "/Library/Application Support/LanVid/Diagnostics");
        }
    }
#else
    if (lv_diag_file_exists("/var/lib/chrono/diagnostics_policy.ini")) {
        lv_diag_str_copy(out, cap, "/var/lib/chrono/diagnostics");
    } else {
        const char* xdg = getenv("XDG_CONFIG_HOME");
        const char* home = getenv("HOME");
        if (xdg && xdg[0] != '\0') {
            (void)snprintf(out, cap, "%s/lanvid/diagnostics", xdg);
        } else if (home && home[0] != '\0') {
            (void)snprintf(out, cap, "%s/.config/lanvid/diagnostics", home);
        } else {
            lv_diag_str_copy(out, cap, "/var/tmp/lanvid_diagnostics");
        }
    }
#endif
}

/* ---- Policy INI Parser & Writer ---- */

LV_DIAG_INLINE int lv_diag_read_policy(const char* policy_path,
                                       int* out_enabled,
                                       int* out_consent_shown) {
    FILE* fp = NULL;
    char line[256];
    int enabled = 0;
    int consent = 0;

    if (out_enabled) *out_enabled = 0;
    if (out_consent_shown) *out_consent_shown = 0;
    if (!policy_path || policy_path[0] == '\0') {
        return 0;
    }

#if defined(_MSC_VER)
    if (fopen_s(&fp, policy_path, "rb") != 0) {
        fp = NULL;
    }
#else
    fp = fopen(policy_path, "rb");
#endif
    if (!fp) {
        return 0;
    }

    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == ';' || *p == '\0' || *p == '\r' || *p == '\n') {
            continue;
        }
        if (lv_diag_strncasecmp_lit(p, "enabled=", 8u)) {
            enabled = (p[8] == '1') ? 1 : 0;
        } else if (lv_diag_strncasecmp_lit(p, "consent_shown=", 14u)) {
            consent = (p[14] == '1') ? 1 : 0;
        }
    }
    fclose(fp);

    if (out_enabled) *out_enabled = enabled;
    if (out_consent_shown) *out_consent_shown = consent;
    return 1;
}

LV_DIAG_INLINE int lv_diag_write_policy(const char* policy_path,
                                        int enabled,
                                        int consent_shown) {
    FILE* fp = NULL;
    if (!policy_path || policy_path[0] == '\0') {
        return 0;
    }
    lv_diag_mkdir_parent(policy_path);
#if defined(_MSC_VER)
    if (fopen_s(&fp, policy_path, "wb") != 0) {
        fp = NULL;
    }
#else
    fp = fopen(policy_path, "wb");
#endif
    if (!fp) {
        return 0;
    }
    (void)fprintf(fp,
                  "[diagnostics]\n"
                  "enabled=%d\n"
                  "consent_shown=%d\n",
                  enabled ? 1 : 0,
                  consent_shown ? 1 : 0);
    fclose(fp);
    return 1;
}

/* ---- Disk Quota Rotator (<= 8 MiB) ---- */

typedef struct LvDiagFileEntry {
    char     path[LV_DIAG_PATH_MAX];
    uint64_t size_bytes;
    uint64_t mtime_sec;
} LvDiagFileEntry;

LV_DIAG_INLINE int lv_diag_has_suffix(const char* name, const char* suffix) {
    size_t nlen = strlen(name);
    size_t slen = strlen(suffix);
    if (nlen < slen) return 0;
    return lv_diag_strncasecmp_lit(name + (nlen - slen), suffix, slen);
}

LV_DIAG_INLINE uint64_t lv_diag_prune_storage_dir(const char* dir_path,
                                                  uint64_t max_bytes,
                                                  const char* active_ring_path) {
    LvDiagFileEntry entries[128];
    size_t count = 0u;
    uint64_t total = 0ULL;
    size_t i, j;

    if (!dir_path || dir_path[0] == '\0' || max_bytes == 0ULL) {
        return 0ULL;
    }

#if defined(_WIN32)
    {
        char pattern[LV_DIAG_PATH_MAX];
        WIN32_FIND_DATAA fd;
        HANDLE h;
        (void)snprintf(pattern, sizeof(pattern), "%s\\*", dir_path);
        h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) {
            return 0ULL;
        }
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            if (!lv_diag_has_suffix(fd.cFileName, ".lvring") &&
                !lv_diag_has_suffix(fd.cFileName, ".lvdiag.old") &&
                !lv_diag_has_suffix(fd.cFileName, ".lvdiag")) {
                continue;
            }
            if (count < 128u) {
                ULARGE_INTEGER sz, ft;
                sz.LowPart = fd.nFileSizeLow;
                sz.HighPart = fd.nFileSizeHigh;
                ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                (void)snprintf(entries[count].path, sizeof(entries[count].path), "%s\\%s", dir_path, fd.cFileName);
                entries[count].size_bytes = sz.QuadPart;
                entries[count].mtime_sec = ft.QuadPart;
                total += sz.QuadPart;
                ++count;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    {
        DIR* d = opendir(dir_path);
        struct dirent* de;
        if (!d) {
            return 0ULL;
        }
        while ((de = readdir(d)) != NULL) {
            char full[LV_DIAG_PATH_MAX];
            struct stat st;
            if (!lv_diag_has_suffix(de->d_name, ".lvring") &&
                !lv_diag_has_suffix(de->d_name, ".lvdiag.old") &&
                !lv_diag_has_suffix(de->d_name, ".lvdiag")) {
                continue;
            }
            (void)snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && count < 128u) {
                lv_diag_str_copy(entries[count].path, sizeof(entries[count].path), full);
                entries[count].size_bytes = (uint64_t)st.st_size;
                entries[count].mtime_sec = (uint64_t)st.st_mtime;
                total += (uint64_t)st.st_size;
                ++count;
            }
        }
        closedir(d);
    }
#endif

    if (total <= max_bytes) {
        return total;
    }

    /* Simple insertion sort by mtime ascending (oldest first) */
    for (i = 1u; i < count; ++i) {
        LvDiagFileEntry key = entries[i];
        j = i;
        while (j > 0u && entries[j - 1u].mtime_sec > key.mtime_sec) {
            entries[j] = entries[j - 1u];
            --j;
        }
        entries[j] = key;
    }

    for (i = 0u; i < count && total > max_bytes; ++i) {
        if (active_ring_path && active_ring_path[0] != '\0' &&
            strcmp(entries[i].path, active_ring_path) == 0) {
            continue;
        }
        if (remove(entries[i].path) == 0) {
            if (total >= entries[i].size_bytes) {
                total -= entries[i].size_bytes;
            } else {
                total = 0ULL;
            }
        }
    }
    return total;
}

/* ---- UI-Freeze Detector (> 250 ms) ---- */

LV_DIAG_INLINE void lv_diag_ui_heartbeat_at(uint64_t mono_ns) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f;
    if (!lv_diag_atomic_load_u8_relaxed(&st->enabled_fast)) {
        return;
    }
    f = st->mmap_file;
    if (!f) {
        return;
    }
    lv_diag_atomic_store_u64_relaxed(&f->header.ui_last_heartbeat_ns, mono_ns);
    lv_diag_atomic_store_u64_relaxed(&f->header.ui_heartbeat_active, 1ULL);
}

LV_DIAG_INLINE void lv_diag_ui_heartbeat(void) {
    if (!lv_diag_is_enabled_fast()) {
        return;
    }
    lv_diag_ui_heartbeat_at(lv_diag_mono_ns());
}

LV_DIAG_INLINE int lv_diag_check_ui_freeze_at(uint64_t now_ns) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f = st->mmap_file;
    uint64_t active, last_hb, stall_ns;

    if (!f || !lv_diag_atomic_load_u8_relaxed(&st->enabled_fast)) {
        return 0;
    }
    active = lv_diag_atomic_load_u64_relaxed(&f->header.ui_heartbeat_active);
    if (active == 0ULL) {
        return 0;
    }
    last_hb = lv_diag_atomic_load_u64_relaxed(&f->header.ui_last_heartbeat_ns);
    if (last_hb == 0ULL || now_ns <= last_hb) {
        return 0;
    }
    stall_ns = now_ns - last_hb;
    if (stall_ns > LV_DIAG_UI_FREEZE_NS && st->ui_last_reported_hb_ns != last_hb) {
        st->ui_last_reported_hb_ns = last_hb;
        (void)lv_diag_atomic_fetch_add_u64(&f->header.ui_freeze_count, 1ULL);
        (void)lv_diag_atomic_fetch_add_u64(&f->counters.values[LV_DIAG_CTR_UI_FREEZES], 1ULL);
        lv_diag_record_at(now_ns, 0u, LV_DIAG_DOM_UI, LV_DIAG_EVT_UI_FREEZE, (int64_t)stall_ns, (int64_t)last_hb);
        return 1;
    }
    return 0;
}

/* ---- Background Maintenance Thread (CPU 0-1 on Linux/ChronoOS) ---- */

#if defined(_WIN32)
LV_DIAG_INLINE DWORD WINAPI lv_diag_bg_thread_proc(LPVOID arg) {
    LvDiagGlobalState* st = (LvDiagGlobalState*)arg;
    uint32_t tick = 0u;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!lv_diag_atomic_load_u8_relaxed(&st->bg_thread_stop)) {
        Sleep(50);
        if (lv_diag_atomic_load_u8_relaxed(&st->bg_thread_stop)) {
            break;
        }
        (void)lv_diag_check_ui_freeze_at(lv_diag_mono_ns());
        ++tick;
        if ((tick % 100u) == 0u) {
            (void)lv_diag_prune_storage_dir(st->storage_dir, st->quota_bytes, st->active_ring_path);
        }
    }
    return 0;
}
#else
LV_DIAG_INLINE void* lv_diag_bg_thread_proc(void* arg) {
    LvDiagGlobalState* st = (LvDiagGlobalState*)arg;
    uint32_t tick = 0u;
#if defined(__linux__) && defined(CPU_ZERO) && defined(CPU_SET)
    {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(0, &cpuset);
        CPU_SET(1, &cpuset);
        (void)sched_setaffinity(0, sizeof(cpuset), &cpuset);
    }
#endif
    while (!lv_diag_atomic_load_u8_relaxed(&st->bg_thread_stop)) {
        struct timespec req;
        req.tv_sec = 0;
        req.tv_nsec = 50000000L; /* 50 ms */
        (void)nanosleep(&req, NULL);
        if (lv_diag_atomic_load_u8_relaxed(&st->bg_thread_stop)) {
            break;
        }
        (void)lv_diag_check_ui_freeze_at(lv_diag_mono_ns());
        ++tick;
        if ((tick % 100u) == 0u) {
            (void)lv_diag_prune_storage_dir(st->storage_dir, st->quota_bytes, st->active_ring_path);
        }
    }
    return NULL;
}
#endif

LV_DIAG_INLINE void lv_diag_stop_bg_thread(LvDiagGlobalState* st) {
    if (!st->bg_thread_running) {
        return;
    }
    lv_diag_atomic_store_u8_release(&st->bg_thread_stop, 1u);
#if defined(_WIN32)
    if (st->bg_thread != NULL) {
        WaitForSingleObject(st->bg_thread, 2000);
        CloseHandle(st->bg_thread);
        st->bg_thread = NULL;
    }
#else
    (void)pthread_join(st->bg_thread, NULL);
#endif
    st->bg_thread_running = 0u;
    lv_diag_atomic_store_u8_release(&st->bg_thread_stop, 0u);
}

LV_DIAG_INLINE void lv_diag_start_bg_thread(LvDiagGlobalState* st) {
    if (st->bg_thread_running) {
        return;
    }
    lv_diag_atomic_store_u8_release(&st->bg_thread_stop, 0u);
#if defined(_WIN32)
    st->bg_thread = CreateThread(NULL, 0, lv_diag_bg_thread_proc, st, 0, NULL);
    if (st->bg_thread != NULL) {
        st->bg_thread_running = 1u;
    }
#else
    if (pthread_create(&st->bg_thread, NULL, lv_diag_bg_thread_proc, st) == 0) {
        st->bg_thread_running = 1u;
    }
#endif
}

/* ---- Crash BlackBox Handler (Zero Heap Calls) ---- */

#if defined(_WIN32)
LV_DIAG_INLINE LONG WINAPI lv_diag_win32_exception_filter(EXCEPTION_POINTERS* info) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f = st->mmap_file;
    if (f && info && info->ExceptionRecord) {
        uint64_t code = (uint64_t)info->ExceptionRecord->ExceptionCode;
        uint64_t pc = (uint64_t)(uintptr_t)info->ExceptionRecord->ExceptionAddress;
        uint32_t tid = (uint32_t)GetCurrentThreadId();
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_code, code);
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_pc, pc);
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_thread_id, (uint64_t)tid);
        (void)lv_diag_atomic_fetch_add_u64(&f->counters.values[LV_DIAG_CTR_CRASHES], 1ULL);
        lv_diag_record_at(lv_diag_mono_ns(), tid, LV_DIAG_DOM_CRASH, LV_DIAG_EVT_CRASH_SIGNAL, (int64_t)code, (int64_t)pc);
    }
    if (st->prev_seh_filter) {
        return st->prev_seh_filter(info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
LV_DIAG_INLINE void lv_diag_posix_signal_handler(int sig, siginfo_t* si, void* uctx) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f = st->mmap_file;
    (void)uctx;
    if (f) {
        uint64_t code = (uint64_t)(uint32_t)sig;
        uint64_t pc = (uint64_t)(uintptr_t)(si ? si->si_addr : NULL);
        uint32_t tid = lv_diag_get_tid();
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_code, code);
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_pc, pc);
        lv_diag_atomic_store_u64_relaxed(&f->header.crash_thread_id, (uint64_t)tid);
        (void)lv_diag_atomic_fetch_add_u64(&f->counters.values[LV_DIAG_CTR_CRASHES], 1ULL);
        lv_diag_record_at(lv_diag_mono_ns(), tid, LV_DIAG_DOM_CRASH, LV_DIAG_EVT_CRASH_SIGNAL, (int64_t)code, (int64_t)pc);
    }
    raise(sig);
}
#endif

LV_DIAG_INLINE void lv_diag_install_crash_handler(void) {
    LvDiagGlobalState* st = lv_diag_state();
    if (st->crash_handler_installed) {
        return;
    }
#if defined(_WIN32)
    st->prev_seh_filter = SetUnhandledExceptionFilter(lv_diag_win32_exception_filter);
#else
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = lv_diag_posix_signal_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGSEGV, &sa, NULL);
        (void)sigaction(SIGABRT, &sa, NULL);
        (void)sigaction(SIGBUS,  &sa, NULL);
        (void)sigaction(SIGFPE,  &sa, NULL);
        (void)sigaction(SIGILL,  &sa, NULL);
    }
#endif
    st->crash_handler_installed = 1u;
}

/* ---- OS/CPU Summary (Sanitized) ---- */

LV_DIAG_INLINE void lv_diag_fill_os_cpu_summary(char* out, size_t cap) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    (void)snprintf(out, cap, "Windows x64/ARM64 | cpus=%lu", (unsigned long)si.dwNumberOfProcessors);
#elif defined(__APPLE__)
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    (void)snprintf(out, cap, "macOS | cpus=%ld", cpus > 0 ? cpus : 1L);
#else
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    (void)snprintf(out, cap, "Linux/ChronoOS | cpus=%ld", cpus > 0 ? cpus : 1L);
#endif
}

/* ---- Mmap Lifecycle (Zero Disk Writes When Disabled) ---- */

LV_DIAG_INLINE void lv_diag_unmap_ring(LvDiagGlobalState* st) {
    lv_diag_atomic_store_u8_release(&st->enabled_fast, 0u);
    lv_diag_stop_bg_thread(st);

#if defined(_WIN32)
    if (st->mmap_file != NULL) {
        UnmapViewOfFile(st->mmap_file);
        st->mmap_file = NULL;
    }
    if (st->map_handle != NULL) {
        CloseHandle(st->map_handle);
        st->map_handle = NULL;
    }
    if (st->file_handle != NULL && st->file_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(st->file_handle);
        st->file_handle = NULL;
    }
#else
    if (st->mmap_file != NULL) {
        (void)munmap(st->mmap_file, LV_DIAG_FILE_BYTES);
        st->mmap_file = NULL;
    }
    if (st->fd >= 0) {
        (void)close(st->fd);
        st->fd = -1;
    }
#endif
    st->active_ring_path[0] = '\0';
}

LV_DIAG_INLINE int lv_diag_map_ring(LvDiagGlobalState* st) {
    char safe_app[64];
    char raw_summary[128];
    uint64_t pid = lv_diag_get_pid();
    size_t i;

    if (st->mmap_file != NULL) {
        return 1;
    }

    lv_diag_mkdir_recursive(st->storage_dir);
    lv_diag_str_copy(safe_app, sizeof(safe_app), st->app_name[0] ? st->app_name : "lanvid");
    for (i = 0u; safe_app[i] != '\0'; ++i) {
        char c = safe_app[i];
        int ok = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_');
        if (!ok) {
            safe_app[i] = '_';
        }
    }

#if defined(_WIN32)
    (void)snprintf(st->active_ring_path, sizeof(st->active_ring_path),
                   "%s\\%s_%llu.lvring", st->storage_dir, safe_app, (unsigned long long)pid);
    st->file_handle = CreateFileA(st->active_ring_path,
                                  GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL,
                                  CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL,
                                  NULL);
    if (st->file_handle == INVALID_HANDLE_VALUE) {
        st->file_handle = NULL;
        return 0;
    }
    {
        LARGE_INTEGER sz;
        sz.QuadPart = (LONGLONG)LV_DIAG_FILE_BYTES;
        if (!SetFilePointerEx(st->file_handle, sz, NULL, FILE_BEGIN) || !SetEndOfFile(st->file_handle)) {
            CloseHandle(st->file_handle);
            st->file_handle = NULL;
            return 0;
        }
    }
    st->map_handle = CreateFileMappingA(st->file_handle, NULL, PAGE_READWRITE, 0, (DWORD)LV_DIAG_FILE_BYTES, NULL);
    if (st->map_handle == NULL) {
        CloseHandle(st->file_handle);
        st->file_handle = NULL;
        return 0;
    }
    st->mmap_file = (LvDiagMmapFile*)MapViewOfFile(st->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, LV_DIAG_FILE_BYTES);
    if (st->mmap_file == NULL) {
        CloseHandle(st->map_handle);
        CloseHandle(st->file_handle);
        st->map_handle = NULL;
        st->file_handle = NULL;
        return 0;
    }
#else
    (void)snprintf(st->active_ring_path, sizeof(st->active_ring_path),
                   "%s/%s_%llu.lvring", st->storage_dir, safe_app, (unsigned long long)pid);
    st->fd = open(st->active_ring_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (st->fd < 0) {
        return 0;
    }
    if (ftruncate(st->fd, (off_t)LV_DIAG_FILE_BYTES) != 0) {
        (void)close(st->fd);
        st->fd = -1;
        return 0;
    }
    {
        void* p = mmap(NULL, LV_DIAG_FILE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, st->fd, 0);
        if (p == MAP_FAILED) {
            (void)close(st->fd);
            st->fd = -1;
            return 0;
        }
        st->mmap_file = (LvDiagMmapFile*)p;
    }
#endif

    memset(st->mmap_file, 0, LV_DIAG_FILE_BYTES);
    st->mmap_file->header.magic = LV_DIAG_MAGIC;
    st->mmap_file->header.version = LV_DIAG_VERSION;
    st->mmap_file->header.header_size = LV_DIAG_HEADER_BYTES;
    st->mmap_file->header.process_id = pid;
    st->mmap_file->header.start_mono_ns = lv_diag_mono_ns();
    st->mmap_file->header.start_utc_sec = (uint64_t)time(NULL);
    (void)lv_diag_sanitize_text(st->app_name, st->mmap_file->header.app_name, sizeof(st->mmap_file->header.app_name));
    (void)lv_diag_sanitize_text(st->app_version, st->mmap_file->header.app_version, sizeof(st->mmap_file->header.app_version));
    lv_diag_fill_os_cpu_summary(raw_summary, sizeof(raw_summary));
    (void)lv_diag_sanitize_text(raw_summary, st->mmap_file->header.os_cpu_summary, sizeof(st->mmap_file->header.os_cpu_summary));

    (void)lv_diag_prune_storage_dir(st->storage_dir, st->quota_bytes, st->active_ring_path);
    lv_diag_atomic_store_u8_release(&st->enabled_fast, 1u);
    lv_diag_start_bg_thread(st);
    return 1;
}

/* ---- Public Lifecycle & Policy API ---- */

LV_DIAG_INLINE int lv_diag_init_with_paths(const char* app_name,
                                           const char* app_version,
                                           const char* policy_path,
                                           const char* storage_dir) {
    LvDiagGlobalState* st = lv_diag_state();
    int policy_enabled = 0;
    int consent_shown = 0;

    if (st->initialized) {
        lv_diag_unmap_ring(st);
    }

#if !defined(_WIN32)
    st->fd = -1;
#endif
    st->quota_bytes = LV_DIAG_DEFAULT_QUOTA_B;
    st->ui_last_reported_hb_ns = 0ULL;
    lv_diag_str_copy(st->app_name, sizeof(st->app_name), app_name ? app_name : "lanvid");
    lv_diag_str_copy(st->app_version, sizeof(st->app_version), app_version ? app_version : "0.0.0");

    if (policy_path && policy_path[0] != '\0') {
        lv_diag_str_copy(st->policy_path, sizeof(st->policy_path), policy_path);
    } else {
        lv_diag_default_policy_path(st->policy_path, sizeof(st->policy_path));
    }

    if (storage_dir && storage_dir[0] != '\0') {
        lv_diag_str_copy(st->storage_dir, sizeof(st->storage_dir), storage_dir);
    } else {
        lv_diag_default_storage_dir(st->storage_dir, sizeof(st->storage_dir));
    }

    (void)lv_diag_read_policy(st->policy_path, &policy_enabled, &consent_shown);
    st->consent_shown = (uint8_t)(consent_shown ? 1u : 0u);
    st->initialized = 1u;

    /* CRITICAL: If enabled=0, create ZERO .lvring files and perform ZERO disk writes. */
    if (!policy_enabled) {
        lv_diag_atomic_store_u8_release(&st->enabled_fast, 0u);
        return 0;
    }

    return lv_diag_map_ring(st);
}

LV_DIAG_INLINE int lv_diag_init(const char* app_name, const char* app_version) {
    return lv_diag_init_with_paths(app_name, app_version, NULL, NULL);
}

LV_DIAG_INLINE int lv_diag_set_policy_enabled(int enabled) {
    LvDiagGlobalState* st = lv_diag_state();
    int want = enabled ? 1 : 0;
    st->consent_shown = 1u;
    if (st->policy_path[0] == '\0') {
        lv_diag_default_policy_path(st->policy_path, sizeof(st->policy_path));
    }
    (void)lv_diag_write_policy(st->policy_path, want, 1);

    if (!want) {
        lv_diag_unmap_ring(st);
        return 1;
    }
    if (st->storage_dir[0] == '\0') {
        lv_diag_default_storage_dir(st->storage_dir, sizeof(st->storage_dir));
    }
    if (st->quota_bytes == 0ULL) {
        st->quota_bytes = LV_DIAG_DEFAULT_QUOTA_B;
    }
    return lv_diag_map_ring(st);
}

LV_DIAG_INLINE void lv_diag_shutdown(void) {
    LvDiagGlobalState* st = lv_diag_state();
    lv_diag_unmap_ring(st);
    st->initialized = 0u;
}

/* ---- JSON (.lvdiag) Report Exporter (Sanitized) ---- */

LV_DIAG_INLINE void lv_diag_write_json_escaped(FILE* fp, const char* s) {
    fputc('"', fp);
    if (s) {
        while (*s != '\0') {
            unsigned char c = (unsigned char)*s++;
            switch (c) {
                case '"':  fputs("\\\"", fp); break;
                case '\\': fputs("\\\\", fp); break;
                case '\b': fputs("\\b",  fp); break;
                case '\f': fputs("\\f",  fp); break;
                case '\n': fputs("\\n",  fp); break;
                case '\r': fputs("\\r",  fp); break;
                case '\t': fputs("\\t",  fp); break;
                default:
                    if (c < 0x20u) {
                        (void)fprintf(fp, "\\u%04x", (unsigned int)c);
                    } else {
                        fputc((int)c, fp);
                    }
                    break;
            }
        }
    }
    fputc('"', fp);
}

LV_DIAG_INLINE int lv_diag_export_report(const char* out_filepath,
                                         const char* extra_hw_json_or_null) {
    LvDiagGlobalState* st = lv_diag_state();
    LvDiagMmapFile* f = st->mmap_file;
    FILE* fp = NULL;
    char san_app[128];
    char san_ver[64];
    char san_os[256];
    char san_extra[2048];
    uint32_t i;

    if (!out_filepath || out_filepath[0] == '\0') {
        return 0;
    }

    lv_diag_mkdir_parent(out_filepath);
#if defined(_MSC_VER)
    if (fopen_s(&fp, out_filepath, "wb") != 0) {
        fp = NULL;
    }
#else
    fp = fopen(out_filepath, "wb");
#endif
    if (!fp) {
        return 0;
    }

    (void)lv_diag_sanitize_text(f ? f->header.app_name : st->app_name, san_app, sizeof(san_app));
    (void)lv_diag_sanitize_text(f ? f->header.app_version : st->app_version, san_ver, sizeof(san_ver));
    if (f && f->header.os_cpu_summary[0] != '\0') {
        (void)lv_diag_sanitize_text(f->header.os_cpu_summary, san_os, sizeof(san_os));
    } else {
        char raw_os[128];
        lv_diag_fill_os_cpu_summary(raw_os, sizeof(raw_os));
        (void)lv_diag_sanitize_text(raw_os, san_os, sizeof(san_os));
    }
    if (extra_hw_json_or_null && extra_hw_json_or_null[0] != '\0') {
        (void)lv_diag_sanitize_text(extra_hw_json_or_null, san_extra, sizeof(san_extra));
    } else {
        san_extra[0] = '\0';
    }

    fputs("{\n", fp);
    (void)fprintf(fp, "  \"format_version\": %u,\n", LV_DIAG_VERSION);
    (void)fprintf(fp, "  \"policy\": { \"enabled\": %d, \"consent_shown\": %d },\n",
                  lv_diag_is_enabled_fast() ? 1 : 0, (int)st->consent_shown);
    fputs("  \"app\": { \"name\": ", fp);
    lv_diag_write_json_escaped(fp, san_app);
    fputs(", \"version\": ", fp);
    lv_diag_write_json_escaped(fp, san_ver);
    (void)fprintf(fp, ", \"pid\": %llu },\n",
                  (unsigned long long)(f ? f->header.process_id : lv_diag_get_pid()));

    fputs("  \"hardware\": { \"os_cpu_summary\": ", fp);
    lv_diag_write_json_escaped(fp, san_os);
    if (san_extra[0] != '\0') {
        fputs(", \"extra\": ", fp);
        lv_diag_write_json_escaped(fp, san_extra);
    }
    fputs(" },\n", fp);

    (void)fprintf(fp, "  \"crash\": { \"code\": %llu, \"pc\": %llu, \"thread_id\": %llu },\n",
                  (unsigned long long)(f ? lv_diag_atomic_load_u64_relaxed(&f->header.crash_code) : 0ULL),
                  (unsigned long long)(f ? lv_diag_atomic_load_u64_relaxed(&f->header.crash_pc) : 0ULL),
                  (unsigned long long)(f ? lv_diag_atomic_load_u64_relaxed(&f->header.crash_thread_id) : 0ULL));

    (void)fprintf(fp, "  \"ui\": { \"freeze_count\": %llu, \"last_heartbeat_ns\": %llu },\n",
                  (unsigned long long)(f ? lv_diag_atomic_load_u64_relaxed(&f->header.ui_freeze_count) : 0ULL),
                  (unsigned long long)(f ? lv_diag_atomic_load_u64_relaxed(&f->header.ui_last_heartbeat_ns) : 0ULL));

    /* Counters */
    fputs("  \"counters\": {", fp);
    if (f) {
        int first = 1;
        for (i = 0u; i < LV_DIAG_COUNTERS_COUNT; ++i) {
            uint64_t val = lv_diag_atomic_load_u64_relaxed(&f->counters.values[i]);
            if (i < LV_DIAG_CTR_NAMED_COUNT || val != 0ULL) {
                (void)fprintf(fp, "%s \"c%u\": %llu", first ? "" : ",", i, (unsigned long long)val);
                first = 0;
            }
        }
    }
    fputs(" },\n", fp);

    /* Chronological ring events */
    fputs("  \"events\": [\n", fp);
    if (f) {
        uint64_t total_seq = lv_diag_atomic_load_u64_relaxed(&f->header.write_seq);
        uint64_t start_seq = (total_seq > LV_DIAG_RING_CAPACITY) ? (total_seq - LV_DIAG_RING_CAPACITY) : 0ULL;
        uint64_t s;
        int first = 1;
        for (s = start_seq; s < total_seq; ++s) {
            const LvDiagRecord* r = &f->ring[s & LV_DIAG_RING_MASK];
            if (!first) {
                fputs(",\n", fp);
            }
            (void)fprintf(fp,
                          "    {\"seq\":%llu,\"ns\":%llu,\"sid\":%u,\"dom\":%u,\"evt\":%u,\"a0\":%lld,\"a1\":%lld}",
                          (unsigned long long)s,
                          (unsigned long long)r->mono_ns,
                          (unsigned int)r->thread_or_stream_id,
                          (unsigned int)r->domain_id,
                          (unsigned int)r->event_id,
                          (long long)r->arg0,
                          (long long)r->arg1);
            first = 0;
        }
        if (!first) {
            fputc('\n', fp);
        }
    }
    fputs("  ]\n}\n", fp);
    fclose(fp);
    return 1;
}

#endif /* LANVID_DIAG_FLIGHT_RECORDER_H */
