/*
 * CrossLink SHM Bus v2.1 — Unified Three-Slot Lock-Free Shared-Memory Architecture:
 *
 *   Slot 1: CrossLink_Virtual_System ("Local\CrossLinkShmV2" / "/crosslink_shm_v2")
 *           SPSC 256x256 planar Int32LSB (24-bit sign-extended) for CrossLinkAsioV2.dll & CrossLinkAudio.driver.
 *   Slot 2: CrossLink_DAW_Direct ("Local\CrossLink_DAW_Direct" / "/CrossLink_DAW_Direct")
 *           SPSC 256x256 planar Int32LSB direct DAW slot (100% binary-compatible 896-byte ClShmHeader,
 *           daw_active_tx_mask[4] Silent-Skip & 60-100 Hz SeqLock LinkTelemetry).
 *   Slot 3: CrossLink_Broadcast_Tap ("Local\CrossLink_Broadcast_Tap" / "/CrossLink_Broadcast_Tap")
 *           SPMC cursorless lock-free 256-ch Int32LSB broadcast tap for simultaneous zero-steal reading by
 *           multiple OBS Studio sources (obs-lanvid.dll), LanVid Monitor, and analyzers, carrying monotonic
 *           write_frame_seq, active_ch_mask[4], chrono_anchor_pts_ns, host_heartbeat_ns, and ch_names[256][16].
 *
 * Plain C11 / C++20, zero heap allocations, zero locks in the audio path.
 */
#ifndef CROSSLINK_CL_VIRTUAL_SHM_H
#define CROSSLINK_CL_VIRTUAL_SHM_H

#include <stddef.h>
#include <stdint.h>
#if defined(__cplusplus)
#include <cstring>
#endif

#if defined(__cplusplus)
#include <atomic>
#define CL_ATOMIC(T) std::atomic<T>
#else
#include <stdatomic.h>
#define CL_ATOMIC(T) _Atomic T
#endif

#if defined(_MSC_VER)
#define CL_ALIGN64 __declspec(align(64))
#else
#define CL_ALIGN64 __attribute__((aligned(64)))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define CL_SHM_MAGIC           0x324D4853534C4C43ULL /* "CLLSSHM2" little-endian */
#define CL_SHM_VERSION         2u
#define CL_SHM_MAX_CH          256u
#define CL_SHM_SYS_CH          2u
#define CL_SHM_RING_FRAMES     8192u                  /* per channel: 170 ms at 48 kHz, 85 ms at 96 kHz */
#define CL_SHM_STALE_NS        200000000LL            /* 200 ms without a heartbeat = the other side is gone */
#define CL_SHM_NAME_POSIX      "/crosslink_shm_v2"
#define CL_SHM_NAME_WIN32      "Local\\CrossLinkShmV2"
#define CL_SHM_VIRTUAL_SYSTEM  "CrossLink_Virtual_System" /* logical alias of the system driver slot */
#define CL_SHM_DAW_DIRECT      "CrossLink_DAW_Direct"     /* logical name of the DAW direct slot */
#define CL_SHM_BROADCAST_TAP   "CrossLink_Broadcast_Tap"  /* logical name of the SPMC broadcast tap slot */
#define CL_SHM_ASIO_MULTI_TX   "CrossLink_ASIO_MultiTx"   /* multi-host ASIO lease table + isolated TX subslot 1 */
#define CL_SHM_MAX_NAME        30u                        /* logical slot name length (macOS PSHMNAMLEN 31 incl. '/') */

/* Multi-host ASIO lease + isolated TX subslot 1 constants */
#define CL_MULTI_TX_MAGIC      0x3158544D534C4C43ULL      /* "CLLSMTX1" little-endian */
#define CL_MULTI_TX_VERSION    1u
#define CL_MULTI_TX_LEASES     4u

/* Slot 3 (SPMC Broadcast Tap) constants */
#define CL_TAP_MAGIC           0x31504154534C4C43ULL /* "CLLSTAP1" little-endian */
#define CL_TAP_VERSION         21u                   /* v2.1 unified tap */
#define CL_TAP_MAX_CH          256u
#define CL_TAP_RING_FRAMES     8192u

/* engine_state values of the telemetry block (= crosslink::EngineState); CL_LINK_OFFLINE is derived by the reader
   when engine_heartbeat_ns is stale */
#define CL_LINK_IDLE           0u
#define CL_LINK_STARTING       1u
#define CL_LINK_WAITING        2u
#define CL_LINK_CALIBRATING    3u
#define CL_LINK_LIVE_L0_EXACT  4u
#define CL_LINK_LIVE           5u
#define CL_LINK_FEC_HEALING    6u
#define CL_LINK_CONCEALING     7u
#define CL_LINK_GAP            8u
#define CL_LINK_ERROR          9u
#define CL_LINK_OFFLINE        255u

/* telem_flags bits */
#define CL_TELEM_TX            1u   /* the engine sends (DAW outputs -> network) */
#define CL_TELEM_RX            2u   /* the engine receives (network -> DAW inputs) */
#define CL_TELEM_MASK_APPLIED  4u   /* the engine honours daw_active_tx_mask (Silent-Skip) */
#define CL_TELEM_SIMPLE_AIR    8u   /* Simple On-Air broadcast cushion (>= 960 smp) + PI-PLL DAC lock */

/* One ring: positions on their own cache lines, then the planar lanes */
typedef struct CL_ALIGN64 ClShmRing {
    CL_ALIGN64 CL_ATOMIC(uint64_t) write_pos;
    CL_ALIGN64 CL_ATOMIC(uint64_t) read_pos;
    CL_ALIGN64 CL_ATOMIC(uint64_t) underruns;   /* consumer found fewer frames than it needed */
    CL_ATOMIC(uint64_t) overruns;               /* producer found no room and dropped the oldest frames */
    uint32_t channels;                          /* lanes in this ring */
    uint32_t frames;                            /* lane length (power of two) */
    uint64_t lane_offset;                       /* byte offset of lane 0 from the start of the mapping */
} ClShmRing;

/* Seqlock-published driver clock anchor */
typedef struct CL_ALIGN64 ClShmClock {
    CL_ATOMIC(uint32_t) seq;                    /* odd while being written */
    uint32_t pad;
    CL_ATOMIC(uint64_t) sample_time;            /* driver IO sample time (frames since the driver started) */
    CL_ATOMIC(int64_t)  host_ns;                /* monotonic ns of that sample time (mach_absolute_time / QPC) */
    CL_ATOMIC(int64_t)  ns_per_frame_q32;       /* measured period (Q32 ns per frame), 0 = not yet known */
} ClShmClock;

typedef struct CL_ALIGN64 ClShmHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t header_bytes;
    uint64_t total_bytes;
    uint32_t max_channels;                      /* CL_SHM_MAX_CH */
    uint32_t ring_frames;                       /* CL_SHM_RING_FRAMES */
    /* --- reserved bytes 32..63: written by the DAW (driver-side client), read by the engine --- */
    CL_ATOMIC(uint64_t) daw_active_tx_mask[CL_SHM_MAX_CH / 64u]; /* DAW outputs that are assigned and not muted; the
                                                    engine sends digital zero (ULAC-256 0 bps) on every other tx
                                                    channel while daw_mask_valid != 0 */

    CL_ALIGN64 CL_ATOMIC(uint32_t) sample_rate;       /* 48000 / 96000: requested by the engine, followed by the driver */
    CL_ATOMIC(uint32_t) active_channels;               /* channels the engine streams (2..256) */
    CL_ATOMIC(uint64_t) channel_mask[CL_SHM_MAX_CH / 64u]; /* channels with live audio (1 bit each) */
    CL_ATOMIC(uint32_t) driver_channels;               /* channels the driver exposes on its multichannel device */
    CL_ATOMIC(uint32_t) sys_in_first;                  /* rx channel pair the 2-ch system device records from */
    CL_ATOMIC(uint32_t) daw_mask_valid;                /* reserved 112..127: 0 = no DAW mask (system drivers) */
    CL_ATOMIC(int32_t)  clock_trim_ppm_q16;            /* offset 116: PI-PLL clock trim to physical DAC (ppm * 65536, +-300 ppm) */
    CL_ATOMIC(uint32_t) engine_hw_period_frames;       /* offset 120: physical output DMA period frames (e.g. 144..480) */
    CL_ATOMIC(uint32_t) active_client_mask;            /* offset 124: bitmask of active multi-host ASIO client leases */

    CL_ALIGN64 CL_ATOMIC(uint64_t) engine_heartbeat;   /* incremented by the engine every ~10 ms */
    CL_ATOMIC(int64_t)  engine_heartbeat_ns;
    CL_ATOMIC(uint32_t) engine_pid;
    /* --- reserved bytes 148..191: read-only link telemetry, written by the engine ~100 times/s through a sequence
       lock (telem_seq odd while writing), read by the DAW UI in O(1) without sockets. Counters wrap (32 bit). --- */
    CL_ATOMIC(uint32_t) telem_seq;
    CL_ATOMIC(uint32_t) engine_state;                  /* CL_LINK_* */
    CL_ATOMIC(uint32_t) wire_mbps_x100;                /* TX + RX wire rate, Mbit/s x 100 */
    CL_ATOMIC(uint32_t) fill_cur_us;                   /* RX playout buffer fill, microseconds */
    CL_ATOMIC(int32_t)  pll_ppm_x1000;                 /* RX PI-PLL correction, ppm x 1000 */
    CL_ATOMIC(uint32_t) fec_healed;                    /* datagrams repaired by FEC */
    CL_ATOMIC(uint32_t) plc_frames;                    /* frames concealed by PLC */
    CL_ATOMIC(uint32_t) underruns;                     /* RX playout + bus underruns */
    CL_ATOMIC(uint32_t) link_gaps;                     /* LINK_GAP episodes */
    CL_ATOMIC(uint32_t) peer_count;                    /* CrossLink nodes seen on the LAN */
    CL_ATOMIC(uint32_t) telem_flags;                   /* CL_TELEM_* */
    CL_ALIGN64 CL_ATOMIC(uint64_t) driver_heartbeat;   /* incremented by the driver on every IO cycle */
    CL_ATOMIC(int64_t)  driver_heartbeat_ns;
    CL_ATOMIC(uint32_t) driver_io_running;             /* bitmask of devices doing IO: 1 = multichannel, 2 = system 2 ch */
    CL_ATOMIC(uint32_t) driver_io_frames;              /* frames moved per IO cycle (host buffer size; 0 = unknown) */
    CL_ATOMIC(uint64_t) driver_io_cycles;

    ClShmClock clock;                                  /* driver sample clock vs host monotonic ns */

    ClShmRing rx;                                      /* engine -> driver inputs */
    ClShmRing tx;                                      /* driver outputs -> engine */
    ClShmRing sys_tx;                                  /* system stereo output -> engine */
} ClShmHeader;

/*
 * Slot 3: SPMC Lock-Free Cursorless Broadcast Tap ("CrossLink_Broadcast_Tap")
 * Single producer (CrossLinkEngine), arbitrary number of concurrent readers (obs-lanvid, LanVid Monitor, meters).
 * Readers track their own local cursor against `write_frame_seq` and NEVER modify shared ring cursors.
 */
typedef struct CL_ALIGN64 ClBroadcastTapBlock {
    /* Cache line 0: identity & geometry */
    uint64_t magic;                             /* CL_TAP_MAGIC */
    uint32_t version;                           /* CL_TAP_VERSION (21) */
    uint32_t header_bytes;
    uint64_t total_bytes;
    uint32_t max_channels;                      /* CL_TAP_MAX_CH (256) */
    uint32_t ring_frames;                       /* CL_TAP_RING_FRAMES (8192) */
    CL_ATOMIC(uint32_t) sample_rate;            /* 48000 / 96000 */
    CL_ATOMIC(uint32_t) active_channels;        /* 2..256 */
    CL_ATOMIC(uint32_t) host_pid;               /* producer PID for crash/restart detection */
    uint32_t reserved0[3];

    /* Cache line 1: lock-free monotonic write cursor, ChronoAnchor PTS, heartbeat & live mask */
    CL_ALIGN64 CL_ATOMIC(uint64_t) write_frame_seq;
    CL_ATOMIC(int64_t)  chrono_anchor_pts_ns;   /* monotonic PTS of write_frame_seq for ULLC camera Lip-Sync */
    CL_ATOMIC(uint64_t) host_heartbeat;
    CL_ATOMIC(int64_t)  host_heartbeat_ns;
    CL_ATOMIC(uint64_t) active_ch_mask[CL_TAP_MAX_CH / 64u];

    /* Channel labels (UTF-8, NUL-terminated) */
    CL_ALIGN64 char ch_names[CL_TAP_MAX_CH][16];

    /* Planar 24-bit-in-Int32LSB audio lanes: pcm[channel][frame & (CL_TAP_RING_FRAMES - 1)] */
    CL_ALIGN64 int32_t pcm[CL_TAP_MAX_CH][CL_TAP_RING_FRAMES];
} ClBroadcastTapBlock;

/*
 * Multi-Host ASIO Client Lease & Isolated Secondary TX Return Subslot ("CrossLink_ASIO_MultiTx")
 * Keeps ClShmHeader (896 B) and Local\CrossLinkShmV2 total size 100% binary-compatible while allowing
 * multiple simultaneous ASIO hosts (e.g. Fairlight Live + VB-Audio Matrix) to read RX cursorlessly
 * without stealing samples and return independent 256-ch TX streams without write_pos races.
 *   Lease 0 -> writes TX into primary ClShmHeader::tx
 *   Lease 1 -> writes TX into ClAsioMultiTxBlock::sub1_ring
 *   Leases 2..3 -> cursorless RX readers
 */
typedef struct CL_ALIGN64 ClShmClientLease {
    CL_ATOMIC(uint32_t) active;                             /* 0 = free, 1 = claiming, 2 = active */
    CL_ATOMIC(uint32_t) pid;                                /* client OS process ID */
    CL_ATOMIC(uint64_t) instance_id;                        /* unique per-IASIO instance nonce */
    CL_ATOMIC(int64_t)  heartbeat_ns;                       /* updated every ASIO callback */
    CL_ATOMIC(uint32_t) io_frames;                          /* client ASIO buffer size B */
    CL_ATOMIC(uint32_t) channels;                           /* client channel count (64 or 256) */
    CL_ATOMIC(uint32_t) mask_valid;                         /* 1 = active_tx_mask populated */
    CL_ATOMIC(uint32_t) rx_channel_mask_ready;              /* reserved / diagnostic */
    CL_ATOMIC(uint64_t) active_tx_mask[CL_SHM_MAX_CH / 64u];
} ClShmClientLease;

typedef struct CL_ALIGN64 ClAsioMultiTxBlock {
    uint64_t magic;                                         /* CL_MULTI_TX_MAGIC */
    uint32_t version;                                       /* CL_MULTI_TX_VERSION */
    uint32_t lease_count;                                   /* CL_MULTI_TX_LEASES */
    uint64_t total_bytes;
    CL_ATOMIC(uint32_t) rx_mask_ready;                      /* 1 when ClShmHeader::channel_mask has full-ring holdoff */
    uint32_t reserved_hdr[9];
    ClShmClientLease leases[CL_MULTI_TX_LEASES];
    ClShmRing sub1_ring;                                    /* isolated 256-ch TX ring for Lease 1 */
    CL_ALIGN64 int32_t sub1_pcm[CL_SHM_MAX_CH][CL_SHM_RING_FRAMES];
} ClAsioMultiTxBlock;

static inline uint64_t cl_shm_align64(uint64_t v) { return (v + 63u) & ~(uint64_t)63u; }

/* Bytes of the whole mapping for the default SPSC geometry */
static inline uint64_t cl_shm_total_bytes(void) {
    const uint64_t h   = cl_shm_align64(sizeof(ClShmHeader));
    const uint64_t big = cl_shm_align64((uint64_t)CL_SHM_MAX_CH * CL_SHM_RING_FRAMES * 4u);
    const uint64_t sys = cl_shm_align64((uint64_t)CL_SHM_SYS_CH * CL_SHM_RING_FRAMES * 4u);
    return h + 2u * big + sys;
}

static inline uint64_t cl_tap_total_bytes(void) {
    return (uint64_t)sizeof(ClBroadcastTapBlock);
}

static inline uint64_t cl_multi_tx_total_bytes(void) {
    return (uint64_t)sizeof(ClAsioMultiTxBlock);
}

static inline int32_t *cl_shm_lane(void *base, const ClShmRing *r, uint32_t ch) {
    return (int32_t *)((uint8_t *)base + r->lane_offset) + (size_t)ch * r->frames;
}

#if defined(__cplusplus)
} /* extern "C" */

static_assert(sizeof(ClShmRing) == 192u && sizeof(ClShmClock) == 64u, "ClShmRing / ClShmClock layout is the bus ABI");
/* the DAW fields live in what was padding: the header and every ring offset stay those of v1.0.0 */
static_assert(sizeof(ClShmHeader) == 896u, "ClShmHeader is 896 bytes");
static_assert(offsetof(ClShmHeader, daw_active_tx_mask) == 32u && offsetof(ClShmHeader, sample_rate) == 64u, "header block 0/1");
static_assert(offsetof(ClShmHeader, daw_mask_valid) == 112u && offsetof(ClShmHeader, engine_heartbeat) == 128u, "header block 1/2");
static_assert(offsetof(ClShmHeader, telem_seq) == 148u && offsetof(ClShmHeader, telem_flags) == 188u, "telemetry block");
static_assert(offsetof(ClShmHeader, driver_heartbeat) == 192u && offsetof(ClShmHeader, clock) == 256u, "header block 3/4");
static_assert(offsetof(ClShmHeader, rx) == 320u && offsetof(ClShmHeader, tx) == 512u && offsetof(ClShmHeader, sys_tx) == 704u, "rings");

namespace crosslink {

/* ---- C++ helpers used by the engine, the drivers and the tests (header-only, no allocation) ---- */

/* Formats a freshly created (zeroed) mapping */
inline void shm_format(void *base) {
    auto *h = static_cast<ClShmHeader *>(base);
    const uint64_t hb  = cl_shm_align64(sizeof(ClShmHeader));
    const uint64_t big = cl_shm_align64(static_cast<uint64_t>(CL_SHM_MAX_CH) * CL_SHM_RING_FRAMES * 4u);
    h->version = CL_SHM_VERSION;
    h->header_bytes = static_cast<uint32_t>(sizeof(ClShmHeader));
    h->total_bytes = cl_shm_total_bytes();
    h->max_channels = CL_SHM_MAX_CH;
    h->ring_frames = CL_SHM_RING_FRAMES;
    h->sample_rate.store(48000u, std::memory_order_relaxed);
    h->active_channels.store(0u, std::memory_order_relaxed);
    h->driver_channels.store(CL_SHM_MAX_CH, std::memory_order_relaxed);
    h->sys_in_first.store(0u, std::memory_order_relaxed);
    h->rx.channels = CL_SHM_MAX_CH;     h->rx.frames = CL_SHM_RING_FRAMES;     h->rx.lane_offset = hb;
    h->tx.channels = CL_SHM_MAX_CH;     h->tx.frames = CL_SHM_RING_FRAMES;     h->tx.lane_offset = hb + big;
    h->sys_tx.channels = CL_SHM_SYS_CH; h->sys_tx.frames = CL_SHM_RING_FRAMES; h->sys_tx.lane_offset = hb + 2u * big;
    std::atomic_thread_fence(std::memory_order_release);
    h->magic = CL_SHM_MAGIC;
}

inline bool shm_valid(const void *base, uint64_t mapped_bytes) {
    const auto *h = static_cast<const ClShmHeader *>(base);
    return base != nullptr && mapped_bytes >= cl_shm_total_bytes() && h->magic == CL_SHM_MAGIC && h->version == CL_SHM_VERSION &&
           h->header_bytes == sizeof(ClShmHeader) && h->total_bytes == cl_shm_total_bytes() && h->rx.frames == CL_SHM_RING_FRAMES;
}

inline uint64_t ring_available(const ClShmRing &r) {
    return r.write_pos.load(std::memory_order_acquire) - r.read_pos.load(std::memory_order_acquire);
}

/*
 * Producer: writes n frames of `channels` lanes. src(ch) returns the planar source of channel ch (or nullptr for
 * silence); stride is the distance between frames of one channel in the source (1 = planar, C = interleaved).
 */
template <typename SrcFn>
inline void ring_write(void *base, ClShmRing &r, uint32_t channels, uint32_t n, SrcFn src, uint32_t stride = 1u) {
    const uint64_t w = r.write_pos.load(std::memory_order_relaxed);
    uint64_t rd = r.read_pos.load(std::memory_order_acquire);
    if (w + n - rd > r.frames) { /* no room: drop the oldest frames */
        const uint64_t nr = w + n - r.frames;
        while (rd < nr && !r.read_pos.compare_exchange_weak(rd, nr, std::memory_order_acq_rel)) {}
        r.overruns.fetch_add(1u, std::memory_order_relaxed);
    }
    const uint32_t mask = r.frames - 1u;
    const uint32_t ch_n = channels < r.channels ? channels : r.channels;
    for (uint32_t c = 0u; c < ch_n; ++c) {
        int32_t *lane = cl_shm_lane(base, &r, c);
        const int32_t *s = src(c);
        for (uint32_t i = 0u; i < n; ++i) lane[(w + i) & mask] = s != nullptr ? s[static_cast<size_t>(i) * stride] : 0;
    }
    r.write_pos.store(w + n, std::memory_order_release);
}

/*
 * Consumer: reads n frames into dst(ch) (stride as above). Missing frames are zero; returns the frames that were
 * really available (the rest is an underrun).
 */
template <typename DstFn>
inline uint32_t ring_read(void *base, ClShmRing &r, uint32_t channels, uint32_t n, DstFn dst, uint32_t stride = 1u) {
    const uint64_t rd = r.read_pos.load(std::memory_order_relaxed);
    const uint64_t w = r.write_pos.load(std::memory_order_acquire);
    const uint64_t avail = w - rd;
    const uint32_t got = avail >= n ? n : static_cast<uint32_t>(avail);
    const uint32_t mask = r.frames - 1u;
    const uint32_t ch_n = channels < r.channels ? channels : r.channels;
    for (uint32_t c = 0u; c < channels; ++c) {
        int32_t *d = dst(c);
        if (d == nullptr) continue;
        if (c >= ch_n) { for (uint32_t i = 0u; i < n; ++i) d[static_cast<size_t>(i) * stride] = 0; continue; }
        const int32_t *lane = cl_shm_lane(base, &r, c);
        for (uint32_t i = 0u; i < got; ++i) d[static_cast<size_t>(i) * stride] = lane[(rd + i) & mask];
        for (uint32_t i = got; i < n; ++i) d[static_cast<size_t>(i) * stride] = 0;
    }
    /* a producer that overran meanwhile moved read_pos forward: keep the larger position */
    uint64_t cur = rd;
    const uint64_t nr = rd + got;
    while (cur < nr && !r.read_pos.compare_exchange_weak(cur, nr, std::memory_order_acq_rel)) {}
    if (got < n) r.underruns.fetch_add(1u, std::memory_order_relaxed);
    return got;
}

/* Driver clock anchor (seqlock) */
inline void clock_publish(ClShmClock &c, uint64_t sample_time, int64_t host_ns, int64_t ns_per_frame_q32) {
    const uint32_t s = c.seq.load(std::memory_order_relaxed);
    c.seq.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    c.sample_time.store(sample_time, std::memory_order_relaxed);
    c.host_ns.store(host_ns, std::memory_order_relaxed);
    c.ns_per_frame_q32.store(ns_per_frame_q32, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    c.seq.store(s + 2u, std::memory_order_release);
}

inline bool clock_read(const ClShmClock &c, uint64_t &sample_time, int64_t &host_ns, int64_t &ns_per_frame_q32) {
    for (int tries = 0; tries < 16; ++tries) {
        const uint32_t s0 = c.seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) continue;
        sample_time = c.sample_time.load(std::memory_order_relaxed);
        host_ns = c.host_ns.load(std::memory_order_relaxed);
        ns_per_frame_q32 = c.ns_per_frame_q32.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (c.seq.load(std::memory_order_relaxed) == s0) return s0 != 0u;
    }
    return false;
}

inline bool engine_alive(const ClShmHeader &h, int64_t now_ns) {
    const int64_t t = h.engine_heartbeat_ns.load(std::memory_order_acquire);
    return t != 0 && now_ns - t < CL_SHM_STALE_NS;
}

/* Platform object name of a logical slot ("" / nullptr / "CrossLink_Virtual_System" = the system slot). */
inline bool shm_platform_name(const char *logical, char *out, size_t cap) {
    if (logical == nullptr || logical[0] == '\0' || std::strcmp(logical, CL_SHM_VIRTUAL_SYSTEM) == 0) {
#if defined(_WIN32)
        const char *d = CL_SHM_NAME_WIN32;
#else
        const char *d = CL_SHM_NAME_POSIX;
#endif
        if (std::strlen(d) + 1u > cap) return false;
        std::memcpy(out, d, std::strlen(d) + 1u);
        return true;
    }
    const size_t n = std::strlen(logical);
    if (n > CL_SHM_MAX_NAME) return false;
    for (size_t i = 0; i < n; ++i) {
        const char ch = logical[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
#if defined(_WIN32)
    const char *pre = "Local\\";
#else
    const char *pre = "/";
#endif
    const size_t p = std::strlen(pre);
    if (p + n + 1u > cap) return false;
    std::memcpy(out, pre, p);
    std::memcpy(out + p, logical, n + 1u);
    return true;
}

/* Link telemetry (engine side writes, DAW side reads) */
struct LinkTelemetry {
    uint32_t engine_state = CL_LINK_OFFLINE;
    double   wire_mbps = 0.0;
    double   fill_ms = 0.0;
    double   pll_ppm = 0.0;
    uint32_t fec_healed = 0u, plc_frames = 0u, underruns = 0u, link_gaps = 0u, peer_count = 0u, flags = 0u;
};

inline void telemetry_publish(ClShmHeader &h, const LinkTelemetry &t) {
    const uint32_t s = h.telem_seq.load(std::memory_order_relaxed);
    h.telem_seq.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    h.engine_state.store(t.engine_state, std::memory_order_relaxed);
    const double mb = t.wire_mbps * 100.0 + 0.5, fu = t.fill_ms * 1000.0 + 0.5, pp = t.pll_ppm * 1000.0;
    h.wire_mbps_x100.store(mb <= 0.0 ? 0u : (mb >= 4.0e9 ? 4000000000u : static_cast<uint32_t>(mb)), std::memory_order_relaxed);
    h.fill_cur_us.store(fu <= 0.0 ? 0u : (fu >= 4.0e9 ? 4000000000u : static_cast<uint32_t>(fu)), std::memory_order_relaxed);
    h.pll_ppm_x1000.store(pp >= 2.0e9 ? 2000000000 : (pp <= -2.0e9 ? -2000000000 : static_cast<int32_t>(pp < 0.0 ? pp - 0.5 : pp + 0.5)), std::memory_order_relaxed);
    h.fec_healed.store(t.fec_healed, std::memory_order_relaxed);
    h.plc_frames.store(t.plc_frames, std::memory_order_relaxed);
    h.underruns.store(t.underruns, std::memory_order_relaxed);
    h.link_gaps.store(t.link_gaps, std::memory_order_relaxed);
    h.peer_count.store(t.peer_count, std::memory_order_relaxed);
    h.telem_flags.store(t.flags, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    h.telem_seq.store(s + 2u, std::memory_order_release);
}

/* consistent snapshot; engine_state = CL_LINK_OFFLINE when the engine heartbeat is stale or nothing was published */
inline bool telemetry_read(const ClShmHeader &h, int64_t now_ns, LinkTelemetry &t) {
    t = LinkTelemetry{};
    const int64_t hb = h.engine_heartbeat_ns.load(std::memory_order_acquire);
    if (hb == 0 || now_ns - hb >= CL_SHM_STALE_NS) return false;
    for (int tries = 0; tries < 16; ++tries) {
        const uint32_t s0 = h.telem_seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u || s0 == 0u) continue;
        LinkTelemetry v{};
        v.engine_state = h.engine_state.load(std::memory_order_relaxed);
        v.wire_mbps = static_cast<double>(h.wire_mbps_x100.load(std::memory_order_relaxed)) / 100.0;
        v.fill_ms = static_cast<double>(h.fill_cur_us.load(std::memory_order_relaxed)) / 1000.0;
        v.pll_ppm = static_cast<double>(h.pll_ppm_x1000.load(std::memory_order_relaxed)) / 1000.0;
        v.fec_healed = h.fec_healed.load(std::memory_order_relaxed);
        v.plc_frames = h.plc_frames.load(std::memory_order_relaxed);
        v.underruns = h.underruns.load(std::memory_order_relaxed);
        v.link_gaps = h.link_gaps.load(std::memory_order_relaxed);
        v.peer_count = h.peer_count.load(std::memory_order_relaxed);
        v.flags = h.telem_flags.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (h.telem_seq.load(std::memory_order_relaxed) == s0) { t = v; return true; }
    }
    return false;
}

/* DAW side: publish the active output mask (bit c = DAW output c+1 assigned and not muted) */
inline void daw_mask_publish(ClShmHeader &h, const uint64_t mask[CL_SHM_MAX_CH / 64u]) {
    for (uint32_t k = 0u; k < CL_SHM_MAX_CH / 64u; ++k) h.daw_active_tx_mask[k].store(mask[k], std::memory_order_relaxed);
    h.daw_mask_valid.store(1u, std::memory_order_release);
}
inline void daw_mask_clear(ClShmHeader &h) { h.daw_mask_valid.store(0u, std::memory_order_release); }

inline bool driver_alive(const ClShmHeader &h, int64_t now_ns) {
    const int64_t t = h.driver_heartbeat_ns.load(std::memory_order_acquire);
    return t != 0 && now_ns - t < CL_SHM_STALE_NS;
}

/* ---- Multi-Host ASIO Lease & Isolated Secondary TX Ring helpers ---- */

inline void multi_tx_format(void *base) {
    auto *b = static_cast<ClAsioMultiTxBlock *>(base);
    std::memset(base, 0, sizeof(ClAsioMultiTxBlock));
    b->version     = CL_MULTI_TX_VERSION;
    b->lease_count = CL_MULTI_TX_LEASES;
    b->total_bytes = sizeof(ClAsioMultiTxBlock);
    b->sub1_ring.channels    = CL_SHM_MAX_CH;
    b->sub1_ring.frames      = CL_SHM_RING_FRAMES;
    b->sub1_ring.lane_offset = offsetof(ClAsioMultiTxBlock, sub1_pcm);
    std::atomic_thread_fence(std::memory_order_release);
    b->magic = CL_MULTI_TX_MAGIC;
}

inline bool multi_tx_valid(const void *base, uint64_t mapped_bytes) {
    const auto *b = static_cast<const ClAsioMultiTxBlock *>(base);
    return base != nullptr && mapped_bytes >= sizeof(ClAsioMultiTxBlock) &&
           b->magic == CL_MULTI_TX_MAGIC && b->version == CL_MULTI_TX_VERSION &&
           b->sub1_ring.frames == CL_SHM_RING_FRAMES;
}

inline bool client_lease_alive(const ClShmClientLease &L, int64_t now_ns) {
    if (L.active.load(std::memory_order_acquire) != 2u) return false;
    const int64_t hb = L.heartbeat_ns.load(std::memory_order_acquire);
    return hb != 0 && (now_ns - hb) < CL_SHM_STALE_NS;
}

/* ---- Slot 3: SPMC Lock-Free Broadcast Tap helpers (0 locks, 0 allocations, 0 sample stealing) ---- */

inline void tap_format(void *base) {
    auto *b = static_cast<ClBroadcastTapBlock *>(base);
    std::memset(base, 0, sizeof(ClBroadcastTapBlock));
    b->version      = CL_TAP_VERSION;
    b->header_bytes = static_cast<uint32_t>(offsetof(ClBroadcastTapBlock, pcm));
    b->total_bytes  = sizeof(ClBroadcastTapBlock);
    b->max_channels = CL_TAP_MAX_CH;
    b->ring_frames  = CL_TAP_RING_FRAMES;
    b->sample_rate.store(48000u, std::memory_order_relaxed);
    b->active_channels.store(0u, std::memory_order_relaxed);
    for (uint32_t c = 0u; c < CL_TAP_MAX_CH; ++c) {
        /* Simple zero-dependency ASCII label "CL Ch 1" .. "CL Ch 256" */
        char *nm = b->ch_names[c];
        nm[0] = 'C'; nm[1] = 'L'; nm[2] = ' '; nm[3] = 'C'; nm[4] = 'h'; nm[5] = ' ';
        uint32_t idx = c + 1u, pos = 6u;
        if (idx >= 100u) { nm[pos++] = static_cast<char>('0' + (idx / 100u)); idx %= 100u; nm[pos++] = static_cast<char>('0' + (idx / 10u)); nm[pos++] = static_cast<char>('0' + (idx % 10u)); }
        else if (idx >= 10u) { nm[pos++] = static_cast<char>('0' + (idx / 10u)); nm[pos++] = static_cast<char>('0' + (idx % 10u)); }
        else { nm[pos++] = static_cast<char>('0' + idx); }
        nm[pos] = '\0';
    }
    std::atomic_thread_fence(std::memory_order_release);
    b->magic = CL_TAP_MAGIC;
}

inline bool tap_valid(const void *base, uint64_t mapped_bytes) {
    const auto *b = static_cast<const ClBroadcastTapBlock *>(base);
    return base != nullptr && mapped_bytes >= sizeof(ClBroadcastTapBlock) &&
           b->magic == CL_TAP_MAGIC && b->version == CL_TAP_VERSION &&
           b->max_channels == CL_TAP_MAX_CH && b->ring_frames == CL_TAP_RING_FRAMES;
}

inline bool tap_host_alive(const ClBroadcastTapBlock &b, int64_t now_ns) {
    const int64_t hb = b.host_heartbeat_ns.load(std::memory_order_acquire);
    return hb != 0 && (now_ns - hb) < (CL_SHM_STALE_NS * 3LL); /* 600 ms tolerance for UI/OBS poll intervals */
}

/* Producer (CrossLinkEngine): publishes `frames` planar 24-bit Int32LSB samples for `channels` lanes */
inline void tap_publish_planar(ClBroadcastTapBlock &b,
                               const int32_t *planar_pcm,
                               uint32_t channels,
                               uint32_t frames,
                               uint32_t planar_stride,
                               uint32_t sample_rate,
                               int64_t anchor_pts_ns,
                               int64_t now_ns) {
    if (frames == 0u || frames > CL_TAP_RING_FRAMES) return;
    const uint32_t ch_n = channels < CL_TAP_MAX_CH ? channels : CL_TAP_MAX_CH;
    const uint64_t w = b.write_frame_seq.load(std::memory_order_relaxed);
    const uint32_t mask = CL_TAP_RING_FRAMES - 1u;
    uint64_t live_mask[CL_TAP_MAX_CH / 64u] = {};

    for (uint32_t c = 0u; c < ch_n; ++c) {
        const int32_t *src = planar_pcm + static_cast<size_t>(c) * planar_stride;
        int32_t *dst = b.pcm[c];
        int32_t or_acc = 0;
        for (uint32_t i = 0u; i < frames; ++i) {
            const int32_t v = src[i];
            or_acc |= v;
            dst[(w + i) & mask] = v;
        }
        if (or_acc != 0) live_mask[c >> 6u] |= (1ULL << (c & 63u));
    }

    b.sample_rate.store(sample_rate, std::memory_order_relaxed);
    b.active_channels.store(ch_n, std::memory_order_relaxed);
    for (uint32_t g = 0u; g < CL_TAP_MAX_CH / 64u; ++g) {
        b.active_ch_mask[g].store(live_mask[g], std::memory_order_relaxed);
    }
    b.chrono_anchor_pts_ns.store(anchor_pts_ns, std::memory_order_relaxed);
    b.host_heartbeat.fetch_add(1u, std::memory_order_relaxed);
    b.host_heartbeat_ns.store(now_ns, std::memory_order_release);
    b.write_frame_seq.store(w + frames, std::memory_order_release);
}

/* Local per-reader state for cursorless SPMC reading (never touches shared memory!) */
struct TapReaderCursor {
    uint64_t read_seq       = 0u;
    uint32_t seen_host_pid  = 0u;
    uint64_t overrun_resets = 0u;
    bool     initialized    = false;

    void reset() {
        read_seq = 0u;
        seen_host_pid = 0u;
        initialized = false;
    }
};

/*
 * Lock-free SPMC reader: reads up to `max_frames` starting from `first_ch` (`num_ch` channels) into planar `out_int32`
 * (stride `out_stride`). Multiple concurrent callers with separate `TapReaderCursor` instances each receive 100% of
 * every published sample with 0 sample stealing.
 */
inline uint32_t tap_read_planar_int32(const ClBroadcastTapBlock &b,
                                      TapReaderCursor &cur,
                                      uint32_t first_ch,
                                      uint32_t num_ch,
                                      int32_t *out_planar,
                                      uint32_t max_frames,
                                      uint32_t out_stride,
                                      int64_t now_ns) {
    if (out_planar == nullptr || max_frames == 0u || num_ch == 0u) return 0u;
    if (!tap_host_alive(b, now_ns)) {
        cur.initialized = false;
        return 0u;
    }
    const uint32_t pid = b.host_pid.load(std::memory_order_acquire);
    const uint64_t w   = b.write_frame_seq.load(std::memory_order_acquire);
    if (!cur.initialized || pid != cur.seen_host_pid || w < cur.read_seq) {
        cur.seen_host_pid = pid;
        cur.read_seq      = (w > max_frames) ? (w - max_frames) : 0u;
        cur.initialized   = true;
    }
    /* If reader fell behind by more than 75% of the ring, jump cleanly to safe margin */
    if (w - cur.read_seq > (CL_TAP_RING_FRAMES - 512u)) {
        cur.read_seq = w - max_frames;
        ++cur.overrun_resets;
    }
    const uint64_t avail = w - cur.read_seq;
    if (avail == 0u) return 0u;
    const uint32_t got = avail > max_frames ? max_frames : static_cast<uint32_t>(avail);
    const uint32_t mask = CL_TAP_RING_FRAMES - 1u;
    const uint32_t act_ch = b.active_channels.load(std::memory_order_relaxed);

    for (uint32_t k = 0u; k < num_ch; ++k) {
        int32_t *dst = out_planar + static_cast<size_t>(k) * out_stride;
        const uint32_t src_ch = first_ch + k;
        if (src_ch >= CL_TAP_MAX_CH || src_ch >= act_ch) {
            std::memset(dst, 0, static_cast<size_t>(got) * sizeof(int32_t));
        } else {
            const int32_t *lane = b.pcm[src_ch];
            for (uint32_t i = 0u; i < got; ++i) {
                dst[i] = lane[(cur.read_seq + i) & mask];
            }
        }
    }

    /* Post-read overrun validation (optimistic SPMC read fence) */
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t w_after = b.write_frame_seq.load(std::memory_order_acquire);
    if (w_after - cur.read_seq > CL_TAP_RING_FRAMES) {
        cur.read_seq = w_after;
        ++cur.overrun_resets;
        return 0u;
    }
    cur.read_seq += got;
    return got;
}

/* Convenience SPMC reader converting 24-bit Int32LSB directly to planar float32 [-1.0, +1.0] for OBS Studio */
inline uint32_t tap_read_planar_f32(const ClBroadcastTapBlock &b,
                                    TapReaderCursor &cur,
                                    uint32_t first_ch,
                                    uint32_t num_ch,
                                    float * const *out_planes,
                                    uint32_t max_frames,
                                    int64_t now_ns) {
    if (out_planes == nullptr || max_frames == 0u || num_ch == 0u) return 0u;
    if (!tap_host_alive(b, now_ns)) {
        cur.initialized = false;
        return 0u;
    }
    const uint32_t pid = b.host_pid.load(std::memory_order_acquire);
    const uint64_t w   = b.write_frame_seq.load(std::memory_order_acquire);
    if (!cur.initialized || pid != cur.seen_host_pid || w < cur.read_seq) {
        cur.seen_host_pid = pid;
        cur.read_seq      = (w > max_frames) ? (w - max_frames) : 0u;
        cur.initialized   = true;
    }
    if (w - cur.read_seq > (CL_TAP_RING_FRAMES - 512u)) {
        cur.read_seq = w - max_frames;
        ++cur.overrun_resets;
    }
    const uint64_t avail = w - cur.read_seq;
    if (avail == 0u) return 0u;
    const uint32_t got = avail > max_frames ? max_frames : static_cast<uint32_t>(avail);
    const uint32_t mask = CL_TAP_RING_FRAMES - 1u;
    const uint32_t act_ch = b.active_channels.load(std::memory_order_relaxed);
    constexpr float kScale24 = 1.0f / 8388608.0f;

    for (uint32_t k = 0u; k < num_ch; ++k) {
        float *dst = out_planes[k];
        if (dst == nullptr) continue;
        const uint32_t src_ch = first_ch + k;
        if (src_ch >= CL_TAP_MAX_CH || src_ch >= act_ch) {
            std::memset(dst, 0, static_cast<size_t>(got) * sizeof(float));
        } else {
            const int32_t *lane = b.pcm[src_ch];
            for (uint32_t i = 0u; i < got; ++i) {
                dst[i] = static_cast<float>(lane[(cur.read_seq + i) & mask]) * kScale24;
            }
        }
    }

    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t w_after = b.write_frame_seq.load(std::memory_order_acquire);
    if (w_after - cur.read_seq > CL_TAP_RING_FRAMES) {
        cur.read_seq = w_after;
        ++cur.overrun_resets;
        return 0u;
    }
    cur.read_seq += got;
    return got;
}

} /* namespace crosslink */
#endif /* __cplusplus */

#endif /* CROSSLINK_CL_VIRTUAL_SHM_H */
