/*
 * CrossLink SHM Ring v2 — the shared-memory bus between a driver-side client (macOS AudioServerPlugIn, Windows ASIO
 * bridge, or a DAW that maps a named direct slot such as "CrossLink_DAW_Direct") and CrossLinkEngine. Plain C11 /
 * C++20, no allocation, no locks in the audio path.
 *
 * Slots: the installed drivers use the system slot (CL_SHM_NAME_POSIX / CL_SHM_NAME_WIN32). A DAW talks to its own
 * engine instance through a named slot (crosslink_node --shm-name CrossLink_DAW_Direct), so it never competes with
 * an installed driver for the SPSC positions of the system slot.
 *
 * Layout (one mapping, every block 64-byte aligned):
 *
 *   ClShmHeader                    control block: magic, version, sizes, heartbeats, clock anchors, counters
 *   ClShmRing rx                   network -> host     (engine writes, driver INPUT streams read)    up to 256 ch
 *   ClShmRing tx                   host -> network     (driver OUTPUT streams write, engine reads)   up to 256 ch
 *   ClShmRing sys_tx               "CrossLink System (2 ch)" output -> engine                          2 ch
 *
 * Every ring is planar int32 (24-bit audio in the low bits, sign-extended: the ULAC-256 sample format), one
 * power-of-two lane of `frames` samples per channel. Positions are absolute 64-bit frame counters:
 *   - the producer writes frames [write_pos, write_pos + n) at lane offset (pos & (frames - 1)), then publishes
 *     write_pos += n with a release store;
 *   - the consumer reads [read_pos, read_pos + n) after an acquire load of write_pos, then publishes read_pos.
 * A consumer that finds fewer than n frames plays silence for the rest and counts an underrun; a producer that
 * finds no room drops the oldest frames by advancing read_pos (counted as an overrun) - neither side ever waits.
 *
 * Clock: the driver publishes (driver_sample_time, driver_clock_ns) pairs through a sequence lock on every IO cycle,
 * so the engine knows the driver's sample clock against its own monotonic clock (feed-forward for the PI-PLL and the
 * ASRC). When CrossLinkEngine is not running (engine_heartbeat stale for more than 200 ms) the driver keeps
 * clocking from its own monotonic timer and renders silence: client applications never stall.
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
#define CL_SHM_DAW_DIRECT      "CrossLink_DAW_Direct" /* logical name of the DAW direct slot (POSIX "/..", Win32 "Local\\..") */
#define CL_SHM_MAX_NAME        30u                    /* logical slot name length (macOS PSHMNAMLEN 31 incl. the '/') */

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
    uint32_t reserved_b[3];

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

static inline uint64_t cl_shm_align64(uint64_t v) { return (v + 63u) & ~(uint64_t)63u; }

/* Bytes of the whole mapping for the default geometry */
static inline uint64_t cl_shm_total_bytes(void) {
    const uint64_t h   = cl_shm_align64(sizeof(ClShmHeader));
    const uint64_t big = cl_shm_align64((uint64_t)CL_SHM_MAX_CH * CL_SHM_RING_FRAMES * 4u);
    const uint64_t sys = cl_shm_align64((uint64_t)CL_SHM_SYS_CH * CL_SHM_RING_FRAMES * 4u);
    return h + 2u * big + sys;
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

/* Platform object name of a logical slot ("" / nullptr = the system slot). Returns false for an invalid name. */
inline bool shm_platform_name(const char *logical, char *out, size_t cap) {
    if (logical == nullptr || logical[0] == '\0') {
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

} /* namespace crosslink */
#endif /* __cplusplus */

#endif /* CROSSLINK_CL_VIRTUAL_SHM_H */
