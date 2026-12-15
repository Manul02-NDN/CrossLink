/*
 * CrossLink SHM Ring v2 — the shared-memory bus between the CrossLink virtual audio driver (macOS AudioServerPlugIn,
 * Windows ASIO bridge / WaveRT) and CrossLinkEngine. Plain C11 / C++20, no allocation, no locks in the audio path.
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

#if defined(CL_SHM_KERNEL)
/* Windows kernel (driver/windows_wdm): no <atomic>; same layout, accessed with Interlocked / ReadAcquire / WriteRelease */
#define CL_ATOMIC(T) volatile T
#elif defined(__cplusplus)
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

    CL_ALIGN64 CL_ATOMIC(uint32_t) sample_rate;       /* 48000 / 96000: requested by the engine, followed by the driver */
    CL_ATOMIC(uint32_t) active_channels;               /* channels the engine streams (2..256) */
    CL_ATOMIC(uint64_t) channel_mask[CL_SHM_MAX_CH / 64u]; /* channels with live audio (1 bit each) */
    CL_ATOMIC(uint32_t) driver_channels;               /* channels the driver exposes on its multichannel device */
    CL_ATOMIC(uint32_t) sys_in_first;                  /* rx channel pair the 2-ch system device records from */

    CL_ALIGN64 CL_ATOMIC(uint64_t) engine_heartbeat;   /* incremented by the engine every ~10 ms */
    CL_ATOMIC(int64_t)  engine_heartbeat_ns;
    CL_ATOMIC(uint32_t) engine_pid;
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

#if defined(__cplusplus) && defined(CL_SHM_KERNEL)
} /* extern "C" */
#endif

#if defined(__cplusplus) && !defined(CL_SHM_KERNEL)
} /* extern "C" */

static_assert(sizeof(ClShmRing) == 192u && sizeof(ClShmClock) == 64u, "ClShmRing / ClShmClock layout is the bus ABI");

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

inline bool driver_alive(const ClShmHeader &h, int64_t now_ns) {
    const int64_t t = h.driver_heartbeat_ns.load(std::memory_order_acquire);
    return t != 0 && now_ns - t < CL_SHM_STALE_NS;
}

} /* namespace crosslink */
#endif /* __cplusplus */

#endif /* CROSSLINK_CL_VIRTUAL_SHM_H */
