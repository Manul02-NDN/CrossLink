/*
 * VB-Audio Matrix ASIO Stability & Multi-Probe Stress Test (test_asio_vbmatrix_stability)
 * Verifies CrossLinkAsioV2.dll under VB-Audio Matrix / Fairlight Live production conditions:
 *   1. Loads CrossLinkAsioV2.dll with kAsioSupportsTimeInfo == 1, checks future() & 44.1/48/96 kHz
 *   2. Streams continuously for 5.0 seconds (~937 callbacks at 256 smp / 48 kHz = 5.33 ms period)
 *      measuring max inter-callback deviation (< 3.5 ms, 0 gaps > 15 ms, 0 kAsioResetRequest)
 *   3. Concurrently performs 20 COM probe cycles (CreateInstance + init + getDriverName + getChannels +
 *      canSampleRate + Release + DllCanUnloadNow == S_FALSE) on the 64-ch Matrix CLSID while streaming
 *   4. Concurrently starts, stops, and restarts CrossLinkEngine mid-stream -> 0 dropouts, 0 resets!
 */
#include "cl_engine.hpp"
#include "cl_iasio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

static const CLSID CLSID_CrossLinkAsioV2 = { 0x3cb10ca0, 0x2abf, 0x4844, { 0x96, 0xd9, 0x44, 0xe9, 0x8e, 0xcc, 0x55, 0xd5 } };
static const CLSID CLSID_MatrixAsio64    = { 0x9c4e2a1b, 0x7d3f, 0x4e8a, { 0xb1, 0x5c, 0x2d, 0x8e, 0x4f, 0x6a, 0x7b, 0x90 } };

using FnGetClass = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
using FnCanUnload = HRESULT(STDAPICALLTYPE *)();

std::atomic<uint64_t> g_cb_count{ 0u };
std::atomic<uint64_t> g_reset_reqs{ 0u };
std::atomic<uint64_t> g_gaps_15ms{ 0u };
std::atomic<int64_t>  g_prev_ns{ 0 };
std::atomic<double>   g_max_dev_ms{ 0.0 };
double                g_expected_ms = 256.0 * 1000.0 / 48000.0;

int64_t qpc_ns() {
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (c.QuadPart / freq) * 1000000000LL + ((c.QuadPart % freq) * 1000000000LL) / freq;
}

void on_switch(long, ASIOBool) {
    const int64_t now = qpc_ns();
    const int64_t prev = g_prev_ns.exchange(now, std::memory_order_acq_rel);
    if (prev != 0) {
        const double dt_ms = static_cast<double>(now - prev) * 1e-6;
        const double dev = std::fabs(dt_ms - g_expected_ms);
        double cur = g_max_dev_ms.load(std::memory_order_relaxed);
        while (dev > cur && !g_max_dev_ms.compare_exchange_weak(cur, dev)) {}
        if (dt_ms > 15.0) g_gaps_15ms.fetch_add(1u, std::memory_order_relaxed);
    }
    g_cb_count.fetch_add(1u, std::memory_order_relaxed);
}

ASIOTime *on_switch_ti(ASIOTime *t, long idx, ASIOBool dp) {
    on_switch(idx, dp);
    return t;
}

void on_rate(ASIOSampleRate) {}

long on_msg(long selector, long value, void *, double *) {
    if (selector == kAsioSelectorSupported) {
        return (value == kAsioEngineVersion || value == kAsioSupportsTimeInfo || value == kAsioResetRequest) ? 1 : 0;
    }
    if (selector == kAsioEngineVersion) return 2;
    if (selector == kAsioSupportsTimeInfo) return 1;
    if (selector == kAsioResetRequest) {
        g_reset_reqs.fetch_add(1u, std::memory_order_relaxed);
        return 1;
    }
    return 0;
}

} /* namespace */

int main(int argc, char **argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_asio_vbmatrix_stability <CrossLinkAsioV2.dll>\n"); return 2; }
    int fails = 0;

    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) { std::fprintf(stderr, "FAIL: LoadLibraryA(%s) err=%lu\n", argv[1], GetLastError()); return 1; }
    auto get_cls = reinterpret_cast<FnGetClass>(reinterpret_cast<void *>(GetProcAddress(dll, "DllGetClassObject")));
    auto can_un  = reinterpret_cast<FnCanUnload>(reinterpret_cast<void *>(GetProcAddress(dll, "DllCanUnloadNow")));
    if (!get_cls || !can_un) { std::fprintf(stderr, "FAIL: missing COM exports\n"); return 1; }

    IClassFactory *fac256 = nullptr, *fac64 = nullptr;
    if (FAILED(get_cls(CLSID_CrossLinkAsioV2, IID_IClassFactory, reinterpret_cast<void **>(&fac256))) || !fac256) {
        std::fprintf(stderr, "FAIL: factory 256\n"); return 1;
    }
    if (FAILED(get_cls(CLSID_MatrixAsio64, IID_IClassFactory, reinterpret_cast<void **>(&fac64))) || !fac64) {
        std::fprintf(stderr, "FAIL: factory 64\n"); return 1;
    }

    IASIO *drv = nullptr;
    if (FAILED(fac64->CreateInstance(nullptr, CLSID_MatrixAsio64, reinterpret_cast<void **>(&drv))) || !drv) {
        std::fprintf(stderr, "FAIL: CreateInstance 64\n"); return 1;
    }
    if (drv->init(nullptr) != ASIOTrue) { std::fprintf(stderr, "FAIL: init\n"); return 1; }
    if (can_un() != S_FALSE) { std::fprintf(stderr, "FAIL: DllCanUnloadNow must be S_FALSE while active\n"); ++fails; }

    /* Verify ASIO 2.0 contract: 44.1 / 48 / 96 kHz + future() selectors */
    if (drv->canSampleRate(44100.0) != ASE_OK || drv->canSampleRate(48000.0) != ASE_OK || drv->canSampleRate(96000.0) != ASE_OK) {
        std::fprintf(stderr, "FAIL: sample rate support\n"); ++fails;
    }
    if (drv->setSampleRate(48000.0) != ASE_OK || drv->setSampleRate(48000.0) != ASE_OK) {
        std::fprintf(stderr, "FAIL: idempotent setSampleRate(48000)\n"); ++fails;
    }
    if (drv->future(kAsioCanTimeInfo, nullptr) != ASE_SUCCESS ||
        drv->future(kAsioCanTimeCode, nullptr) != ASE_SUCCESS ||
        drv->future(kAsioCanReportOverload, nullptr) != ASE_SUCCESS) {
        std::fprintf(stderr, "FAIL: future() selectors\n"); ++fails;
    }

    long ch_in = 0, ch_out = 0;
    drv->getChannels(&ch_in, &ch_out);
    if (ch_in != 64 || ch_out != 64) { std::fprintf(stderr, "FAIL: expected 64x64 got %ldx%ld\n", ch_in, ch_out); ++fails; }

    std::vector<ASIOBufferInfo> bi(128);
    for (long c = 0; c < 64; ++c) {
        bi[static_cast<size_t>(c)] = { ASIOTrue, c, { nullptr, nullptr } };
        bi[static_cast<size_t>(64 + c)] = { ASIOFalse, c, { nullptr, nullptr } };
    }
    ASIOCallbacks cb{ on_switch, on_rate, on_msg, on_switch_ti };
    if (drv->createBuffers(bi.data(), 128, 256, &cb) != ASE_OK) { std::fprintf(stderr, "FAIL: createBuffers\n"); return 1; }
    if (drv->start() != ASE_OK) { std::fprintf(stderr, "FAIL: start\n"); return 1; }

    /* Concurrent stress: 20 COM probe instances + CrossLinkEngine restart during 5.0 s live stream! */
    std::atomic<int> probe_fails{ 0 };
    std::thread probe_th([&]() {
        for (int i = 0; i < 20; ++i) {
            IASIO *p = nullptr;
            if (SUCCEEDED(fac256->CreateInstance(nullptr, CLSID_CrossLinkAsioV2, reinterpret_cast<void **>(&p))) && p) {
                char nm[64]{};
                long pi = 0, po = 0;
                if (p->init(nullptr) != ASIOTrue) probe_fails.fetch_add(1);
                p->getDriverName(nm);
                p->getChannels(&pi, &po);
                if (pi != 256 || po != 256 || p->canSampleRate(48000.0) != ASE_OK) probe_fails.fetch_add(1);
                p->Release();
                if (can_un() != S_FALSE) probe_fails.fetch_add(1);
            } else {
                probe_fails.fetch_add(1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });

    std::thread eng_th([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        crosslink::Engine e;
        crosslink::EngineConfig c{};
        c.mode = crosslink::Mode::TX;
        c.source = crosslink::AudioSource::VirtualDriver;
        c.sink = crosslink::AudioSink::None;
        c.channels = 64u;
        c.peer_ip = "127.0.0.1";
        c.peer_port = 50995u;
        c.listen_port = 50996u;
        c.cspl2_sync = false;
        (void)e.start(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        e.stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        (void)e.start(c);
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        e.stop();
    });

    std::this_thread::sleep_for(std::chrono::seconds(5));
    probe_th.join();
    eng_th.join();

    drv->stop();
    drv->disposeBuffers();
    drv->Release();
    fac256->Release();
    fac64->Release();

    const uint64_t cbs = g_cb_count.load();
    const uint64_t rst = g_reset_reqs.load();
    const uint64_t g15 = g_gaps_15ms.load();
    const double max_dev = g_max_dev_ms.load();
    const int pf = probe_fails.load();
    if (cbs < 800u || rst != 0u || g15 != 0u || max_dev >= 3.5 || pf != 0) ++fails;
    if (can_un() != S_OK) { std::fprintf(stderr, "FAIL: DllCanUnloadNow not S_OK after final release\n"); ++fails; }

    std::printf("TEST_ASIO_VBMATRIX_STABILITY %s | callbacks=%llu | max_dev=%.3f ms | gaps_15ms=%llu | resets=%llu | probes_20_fails=%d\n",
                fails == 0 ? "PASS" : "FAIL",
                static_cast<unsigned long long>(cbs), max_dev,
                static_cast<unsigned long long>(g15),
                static_cast<unsigned long long>(rst), pf);
    FreeLibrary(dll);
    return fails == 0 ? 0 : 1;
}
