#include "crosslink/cl_shm_map.hpp"
#include "ulac/ulac.h"
#include "ulac/ulac_cpu_simd.hpp"
#include "test_signals.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace {

std::atomic<bool>     g_rt_guard{false};
std::atomic<uint64_t> g_rt_allocs{0u};

} /* namespace */

void *operator new(std::size_t sz) {
    if (g_rt_guard.load(std::memory_order_relaxed)) {
        g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    }
    void *p = std::malloc(sz ? sz : 1u);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main() {
    const bool hw_avx2 = ulac::simd::hw_has_avx2();
    (void)ulac::simd::cpu_has_avx2();

    /* 1. Verify ULAC-256 runtime CPUID AVX2 vs forced SSE4.2 equivalence inside CrossLink */
    constexpr uint16_t kCh = 16u;
    constexpr uint16_t kN  = 96u;
    const std::vector<int32_t> pcm =
        ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, kCh, kN, 24u, 0u);

    ulac_config_t cfg{};
    cfg.num_channels  = kCh;
    cfg.frame_size    = kN;
    cfg.bit_depth     = 24u;
    cfg.tile_size     = 8u;
    cfg.shift_s       = 0u;
    cfg.noise_shaping = ULAC_NS_NONE;
    cfg.qmode         = ULAC_QMODE_FIXED_SHIFT;
    cfg.profile       = 0u;
    cfg.num_threads   = 1u;

    const size_t cap = ulac_max_encoded_size(&cfg);
    std::vector<uint8_t> pkt_avx2(cap, 0u), pkt_sse(cap, 0u);
    std::vector<int32_t> dec_avx2(static_cast<size_t>(kCh) * kN, 0);
    std::vector<int32_t> dec_sse(static_cast<size_t>(kCh) * kN, 0);

    /* 2. Verify LegacyBusMirror SSE2 Int32_24 -> float32 conversion accuracy (< 1e-6 vs scalar) */
    crosslink::LegacyBusMirror mirror;
    if (!mirror.open("Local\\CrossLinkArch03bTestBus", true) || mirror.layout() == nullptr) {
        std::fprintf(stderr, "FAIL [CrossLink ARCH-03B]: LegacyBusMirror::open failed\n");
        return 1;
    }
    mirror.layout()->hdr.driver_heartbeat_ms.store(1000u, std::memory_order_relaxed);

    size_t sz_avx2 = 0u, sz_sse = 0u;
    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_rt_guard.store(true, std::memory_order_relaxed);

    ulac::simd::set_force_sse42(false);
    const bool ok1 = ulac_encode_superframe(&cfg, pcm.data(), pkt_avx2.data(), cap, &sz_avx2, nullptr) == ULAC_OK &&
                     ulac_decode_superframe(pkt_avx2.data(), sz_avx2, dec_avx2.data(), dec_avx2.size(), nullptr) == ULAC_OK;

    ulac::simd::set_force_sse42(true);
    const bool ok2 = !ulac::simd::cpu_has_avx2() &&
                     ulac_encode_superframe(&cfg, pcm.data(), pkt_sse.data(), cap, &sz_sse, nullptr) == ULAC_OK &&
                     ulac_decode_superframe(pkt_sse.data(), sz_sse, dec_sse.data(), dec_sse.size(), nullptr) == ULAC_OK;
    ulac::simd::set_force_sse42(false);

    const bool mirrored = mirror.mirror_rx_from_int32_24(pcm.data(), kCh, kN, kN, 1000u);

    g_rt_guard.store(false, std::memory_order_relaxed);

    if (!ok1 || !ok2 || !mirrored) {
        std::fprintf(stderr, "FAIL [CrossLink ARCH-03B]: encode/decode/mirror failed\n");
        return 1;
    }
    if (sz_avx2 != sz_sse || std::memcmp(pkt_avx2.data(), pkt_sse.data(), sz_avx2) != 0 ||
        dec_avx2 != pcm || dec_sse != pcm) {
        std::fprintf(stderr, "FAIL [CrossLink ARCH-03B]: AVX2 vs forced SSE4.2 mismatch\n");
        return 1;
    }

    constexpr float kScale24 = 1.0f / 8388608.0f;
    float max_err = 0.0f;
    for (uint32_t c = 0u; c < kCh; ++c) {
        for (uint32_t i = 0u; i < kN; ++i) {
            const float ref = static_cast<float>(pcm[static_cast<size_t>(c) * kN + i]) * kScale24;
            const float got = mirror.layout()->rx.data[c][i];
            const float err = std::fabs(ref - got);
            if (err > max_err) max_err = err;
        }
    }
    mirror.close();
    if (max_err > 1e-6f) {
        std::fprintf(stderr, "FAIL [CrossLink ARCH-03B]: LegacyBusMirror max_err=%.9g > 1e-6\n", max_err);
        return 1;
    }

    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);
    if (rt_allocs != 0u) {
        std::fprintf(stderr, "FAIL [CrossLink ARCH-03B]: rt_allocs=%llu\n", static_cast<unsigned long long>(rt_allocs));
        return 1;
    }

    std::printf("PASS [CrossLink test_arch03b_simd_cpuid_equivalence]: hw_avx2=%d ulac=bit-exact mirror_err=%.9g rt_alloc=0\n",
                hw_avx2 ? 1 : 0, max_err);
    return 0;
}
