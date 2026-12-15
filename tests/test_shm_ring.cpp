/*
 * test_shm_ring: CrossLink SHM Ring v2 - layout (64-byte alignment), format / validation, planar SPSC transfer of
 * 256 channels bit-exact across threads, overrun / underrun accounting, clock seqlock, and a real POSIX / Win32
 * shared-memory object mapped twice (two views of one bus).
 */
#include "crosslink/cl_shm_map.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using namespace crosslink;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++g_fail; } } while (0)

static int32_t sample(uint64_t frame, uint32_t ch) {
    uint64_t x = frame * 0x9E3779B97F4A7C15ULL ^ (static_cast<uint64_t>(ch) << 40);
    x ^= x >> 29; x *= 0xBF58476D1CE4E5B9ULL; x ^= x >> 32;
    return static_cast<int32_t>(x & 0xFFFFFFu) - 0x800000;
}

int main() {
    /* layout */
    static_assert(offsetof(ClShmHeader, rx) % 64u == 0u, "rx ring not 64-byte aligned");
    static_assert(offsetof(ClShmRing, read_pos) - offsetof(ClShmRing, write_pos) >= 64u, "positions share a cache line");
    static_assert(alignof(ClShmHeader) == 64u, "header alignment");
    CHECK(cl_shm_total_bytes() % 64u == 0u, "total size");
    std::printf("SHM_LAYOUT header=%zu B total=%llu B (%.2f MB) rings: rx/tx 256 ch x %u frames, sys_tx 2 ch\n", sizeof(ClShmHeader),
                static_cast<unsigned long long>(cl_shm_total_bytes()), cl_shm_total_bytes() / 1048576.0, CL_SHM_RING_FRAMES);

    /* in-process bus */
    std::vector<uint8_t> mem(cl_shm_total_bytes() + 64u, 0u);
    void *base = mem.data() + ((64u - (reinterpret_cast<uintptr_t>(mem.data()) & 63u)) & 63u);
    shm_format(base);
    CHECK(shm_valid(base, cl_shm_total_bytes()), "format/valid");
    auto *h = static_cast<ClShmHeader *>(base);

    /* 256 ch, producer (driver output) and consumer (engine) threads, 48-frame and 32-frame blocks: bit-exact */
    const uint64_t total = 48000u * 3u;
    std::atomic<bool> done{false};
    uint64_t mismatches = 0u, got_frames = 0u;
    std::thread prod([&]() {
        std::vector<int32_t> blk(256u * 48u);
        for (uint64_t f = 0u; f < total; f += 48u) {
            for (uint32_t c = 0u; c < 256u; ++c) for (uint32_t i = 0u; i < 48u; ++i) blk[c * 48u + i] = sample(f + i, c);
            while (ring_available(h->tx) + 48u > h->tx.frames) std::this_thread::yield(); /* test only: no overrun wanted */
            ring_write(base, h->tx, 256u, 48u, [&](uint32_t c) { return blk.data() + c * 48u; });
        }
        done.store(true);
    });
    std::vector<int32_t> out(256u * 32u);
    uint64_t pos = 0u;
    while (pos < total) {
        if (ring_available(h->tx) < 32u) { if (done.load() && ring_available(h->tx) < 32u && pos + 32u > total) break; std::this_thread::yield(); continue; }
        const uint32_t g = ring_read(base, h->tx, 256u, 32u, [&](uint32_t c) { return out.data() + c * 32u; });
        for (uint32_t c = 0u; c < 256u; ++c) for (uint32_t i = 0u; i < g; ++i) if (out[c * 32u + i] != sample(pos + i, c)) ++mismatches;
        pos += g;
        got_frames += g;
    }
    prod.join();
    CHECK(mismatches == 0u, "SPSC mismatches=%llu", static_cast<unsigned long long>(mismatches));
    CHECK(h->tx.underruns.load() == 0u && h->tx.overruns.load() == 0u, "unexpected xruns");
    std::printf("SHM_SPSC 256 ch frames=%llu mismatches=%llu max_err=0 underruns=%llu overruns=%llu\n", static_cast<unsigned long long>(got_frames),
                static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(h->tx.underruns.load()), static_cast<unsigned long long>(h->tx.overruns.load()));

    /* underrun: reading more than available plays zeros and counts one underrun */
    std::vector<int32_t> z(4u * 64u, 7);
    const uint32_t g = ring_read(base, h->rx, 4u, 64u, [&](uint32_t c) { return z.data() + c * 64u; });
    bool zeros = true;
    for (int32_t v : z) zeros = zeros && v == 0;
    CHECK(g == 0u && zeros && h->rx.underruns.load() == 1u, "underrun accounting");
    /* overrun: writing past the ring drops the oldest frames, the newest survive */
    std::vector<int32_t> blk(4096u);
    for (uint32_t k = 0u; k < 3u; ++k) {
        for (uint32_t i = 0u; i < 4096u; ++i) blk[i] = static_cast<int32_t>(k * 4096u + i);
        ring_write(base, h->rx, 1u, 4096u, [&](uint32_t) { return blk.data(); });
    }
    CHECK(h->rx.overruns.load() == 1u && ring_available(h->rx) == 8192u, "overrun accounting avail=%llu", static_cast<unsigned long long>(ring_available(h->rx)));
    std::vector<int32_t> one(8192u);
    (void)ring_read(base, h->rx, 1u, 8192u, [&](uint32_t) { return one.data(); });
    CHECK(one[0] == 4096 && one[8191] == 3 * 4096 - 1, "overrun kept the newest frames (%d..%d)", one[0], one[8191]);

    /* clock seqlock */
    clock_publish(h->clock, 123456u, 987654321, static_cast<int64_t>((1e9 / 48000.0) * 4294967296.0));
    uint64_t st = 0u; int64_t hn = 0, q = 0;
    CHECK(clock_read(h->clock, st, hn, q) && st == 123456u && hn == 987654321, "clock seqlock");

    /* real shared-memory object, two views */
    ShmMapping a, b;
    const char *name =
#if defined(_WIN32)
        "Local\\CrossLinkShmV2_test";
#else
        "/crosslink_shm_v2_test";
#endif
    const bool oa = a.open(name, true);
    const bool ob = b.open(name, false);
    CHECK(oa && ob, "shm open a=%d b=%d", oa ? 1 : 0, ob ? 1 : 0);
    if (oa && ob) {
        std::vector<int32_t> s(256u * 48u), d(256u * 48u);
        for (uint32_t i = 0u; i < s.size(); ++i) s[i] = sample(i, 3u);
        ring_write(a.base(), a.header()->rx, 256u, 48u, [&](uint32_t c) { return s.data() + c * 48u; });
        (void)ring_read(b.base(), b.header()->rx, 256u, 48u, [&](uint32_t c) { return d.data() + c * 48u; });
        CHECK(std::memcmp(s.data(), d.data(), s.size() * 4u) == 0, "cross-view transfer");
        std::printf("SHM_OS_OBJECT two views of %s: 256 ch x 48 frames bit-exact=%d\n", name, std::memcmp(s.data(), d.data(), s.size() * 4u) == 0 ? 1 : 0);
    }
    b.close();
    a.unlink();
    a.close();
    std::printf("%s test_shm_ring failures=%d\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
