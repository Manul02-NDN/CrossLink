/*
 * test_multi_device_matrix_routing — CrossLink v1.3.0-fabric certification test:
 *   - 3 simultaneous local devices (Virtual System 0, Virtual DAW 1, Secondary Physical Soundcard 3 @ +75 ppm drift)
 *   - Preallocated PolyphaseAsrc compensates +75 ppm drift with 0 RT heap allocations
 *   - Sparse LocalPatchbay routes 0.0 dB Unity Split (bit-exact max_err == 0), Summing Mix, and updates Silent-Skip mask
 */
#include "cl_multi_device.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

static std::atomic<bool>     g_rt_guard{false};
static std::atomic<uint64_t> g_rt_allocs{0u};

void *operator new(std::size_t sz) {
    if (g_rt_guard.load(std::memory_order_relaxed)) g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    void *p = std::malloc(sz == 0u ? 1u : sz);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main() {
    using namespace crosslink;
    int fails = 0;

    MultiDeviceRack rack;
    std::string err;

    /* Configure 3 simultaneous local devices */
    LocalDeviceDesc d0{};
    d0.dev_id = 0u; d0.is_virtual = true; d0.in_channels = 8u; d0.out_channels = 8u; d0.is_clock_master = true; d0.name = "VirtualSystem";
    LocalDeviceDesc d1{};
    d1.dev_id = 1u; d1.is_virtual = true; d1.in_channels = 8u; d1.out_channels = 8u; d1.name = "DawDirect";
    LocalDeviceDesc d3{};
    d3.dev_id = 3u; d3.is_virtual = false; d3.in_channels = 4u; d3.out_channels = 4u; d3.is_primary_out = true; d3.asrc_ppm = 75.0; d3.name = "USB-Card-75ppm";

    if (!rack.configure_slot(0u, d0, 48000u, 256u, false, err)) { std::printf("FAIL slot 0: %s\n", err.c_str()); return 1; }
    if (!rack.configure_slot(1u, d1, 48000u, 256u, false, err)) { std::printf("FAIL slot 1: %s\n", err.c_str()); return 1; }
    if (!rack.configure_slot(3u, d3, 48000u, 256u, false, err)) { std::printf("FAIL slot 3: %s\n", err.c_str()); return 1; }
    rack.set_slot_drift_ppm(3u, 75.0);

    /* Configure LocalPatchbay:
     *   - Unity 0.0 dB Split: Slot 0 Ch 0 -> LAN Trunk TX Ch 0 AND Slot 3 Primary Out Ch 0 (must be bit-exact max_err == 0!)
     *   - Unity 0.0 dB Split: Slot 0 Ch 1 -> LAN Trunk TX Ch 1 AND Slot 3 Primary Out Ch 1
     *   - Secondary drifted device Slot 3 Ch 0 -> LAN Trunk TX Ch 4
     *   - Summing Mix: Slot 0 Ch 2 + Slot 1 Ch 2 -> Slot 1 Out Ch 0
     */
    auto &pb = rack.patchbay();
    pb.clear();
    pb.add_route({ 0u, 0u, kDevIdLanTrunk, 0u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "UnityTx0" });
    pb.add_route({ 0u, 0u, 3u,             0u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "UnityMonL" });
    pb.add_route({ 0u, 1u, kDevIdLanTrunk, 1u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "UnityTx1" });
    pb.add_route({ 0u, 1u, 3u,             1u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "UnityMonR" });
    pb.add_route({ 3u, 0u, kDevIdLanTrunk, 4u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "DriftTx4" });
    pb.add_route({ 0u, 2u, 1u,             0u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "SumA" });
    pb.add_route({ 1u, 2u, 1u,             0u, 0, CHRONO_ROUTE_FLAG_ACTIVE, "SumB" });

    const LocalPatchSnapshot snap = pb.snapshot();
    /* Verify Silent-Skip active_tx_mask[0] has bits 0, 1, 4 set (= 0x13) */
    if (snap.active_tx_mask[0] != 0x13ULL || snap.active_tx_mask[1] != 0ULL) {
        std::printf("FAIL Silent-Skip mask expected 0x13 got 0x%llx\n", static_cast<unsigned long long>(snap.active_tx_mask[0]));
        ++fails;
    }

    constexpr uint32_t kStride = 128u;
    constexpr uint32_t kFrames = 48u;
    std::vector<int32_t> in0(8u * kStride, 0), in1(8u * kStride, 0), in3_raw(4u * kStride, 0), in3_asrc(4u * kStride, 0);
    std::vector<int32_t> out0(8u * kStride, 0), out1(8u * kStride, 0), out3(4u * kStride, 0);
    std::vector<int32_t> lan_rx(16u * kStride, 0), lan_tx(16u * kStride, 0);

    for (uint32_t f = 0u; f < kFrames; ++f) {
        in0[0u * kStride + f] = static_cast<int32_t>(1000000 + static_cast<int32_t>(f) * 137);
        in0[1u * kStride + f] = static_cast<int32_t>(-500000 + static_cast<int32_t>(f) * 91);
        in0[2u * kStride + f] = 123456;
        in1[2u * kStride + f] = 654321;
        in3_raw[0u * kStride + f] = static_cast<int32_t>(std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(f) / 48000.0) * 4000000.0);
    }

    const int32_t *in_ptrs[4]  = { in0.data(), in1.data(), nullptr, in3_asrc.data() };
    const uint16_t in_ch[4]    = { 8u, 8u, 0u, 4u };
    int32_t       *out_ptrs[4] = { out0.data(), out1.data(), nullptr, out3.data() };
    const uint16_t out_ch[4]   = { 8u, 8u, 0u, 4u };

    /* Warm up 1 block before enabling RT alloc guard (matches real pre-fill) */
    (void)rack.process_slot_input_rt(3u, in3_raw.data(), kFrames, kStride, in3_asrc.data(), kStride, kStride);

    /* Hard-RT loop: 200 blocks (200 ms @ 48 kHz) with +75 ppm ASRC + LocalPatchbay routing */
    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_rt_guard.store(true, std::memory_order_release);

    int32_t max_err = 0;
    uint32_t total_asrc_out = 0u;
    for (int blk = 0; blk < 200; ++blk) {
        const uint32_t produced = rack.process_slot_input_rt(3u, in3_raw.data(), kFrames, kStride, in3_asrc.data(), kStride, kStride);
        total_asrc_out += produced;
        LocalPatchbay::apply_rt(snap, in_ptrs, in_ch, out_ptrs, out_ch, 4u,
                                lan_rx.data(), 16u, lan_tx.data(), 16u, kFrames, kStride);
        for (uint32_t f = 0u; f < kFrames; ++f) {
            const int32_t e0 = std::abs(lan_tx[0u * kStride + f] - in0[0u * kStride + f]);
            const int32_t e1 = std::abs(out3[0u * kStride + f]   - in0[0u * kStride + f]);
            const int32_t e2 = std::abs(out1[0u * kStride + f]   - (123456 + 654321));
            if (e0 > max_err) max_err = e0;
            if (e1 > max_err) max_err = e1;
            if (e2 > max_err) max_err = e2;
        }
    }
    g_rt_guard.store(false, std::memory_order_release);

    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);
    const uint64_t xruns = rack.total_xruns();
    if (rt_allocs != 0u) { std::printf("FAIL rt_allocs=%llu != 0\n", static_cast<unsigned long long>(rt_allocs)); ++fails; }
    if (max_err != 0)    { std::printf("FAIL max_err=%d != 0\n", max_err); ++fails; }
    if (xruns != 0u)     { std::printf("FAIL xruns=%llu != 0\n", static_cast<unsigned long long>(xruns)); ++fails; }
    if (total_asrc_out < 9500u) { std::printf("FAIL asrc produced too few frames (%u)\n", total_asrc_out); ++fails; }

    std::printf("MULTI_DEVICE_MATRIX rt_alloc=%llu max_err=%d xruns=%llu asrc_75ppm_frames=%u silent_skip_mask=0x%llx\n",
                static_cast<unsigned long long>(rt_allocs), max_err,
                static_cast<unsigned long long>(xruns), total_asrc_out,
                static_cast<unsigned long long>(snap.active_tx_mask[0]));
    std::printf("%s test_multi_device_matrix_routing failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
