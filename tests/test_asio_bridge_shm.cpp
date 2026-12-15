/*
 * test_asio_bridge_shm (Windows) — loads CrossLinkAsioV2.dll exactly like an ASIO host (LoadLibrary ->
 * DllGetClassObject -> IClassFactory::CreateInstance(CLSID as IID)), without registering it in the system, and checks:
 *   1. IASIO identity: name, 256 in / 256 out, Int32LSB, buffer sizes, 48 / 96 kHz accepted, 44.1 kHz refused;
 *   2. no engine: inputs silent;
 *   3. full chain at host buffer B (default 256): ASIO outputs -> SHM tx -> CrossLinkEngine TX -> UDP 127.0.0.1:50217
 *      -> engine RX (L0 LOCKED 12 ms RAID-6, ASRC bypass) -> SHM rx -> ASIO inputs: every channel compared with
 *      what was sent (StudioHarmonicMix on 1..255, sample-index ramp on 256): max_err must be 0, 0 xruns after the
 *      first audio frame.
 * usage: test_asio_bridge_shm <CrossLinkAsioV2.dll> [buffer 32..2048]
 */
#include "../driver/windows_asio_bridge/cl_iasio.h"

#include "cl_engine.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "test_signals.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace crosslink;

static const CLSID kClsid = { 0x3cb10ca0, 0x2abf, 0x4844, { 0x96, 0xd9, 0x44, 0xe9, 0x8e, 0xcc, 0x55, 0xd5 } };

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

namespace {
constexpr uint32_t F = 48u;
long B = 256;
std::vector<ASIOBufferInfo> g_bi;
std::vector<std::vector<int32_t>> g_loop; /* StudioHarmonicMix frames (planar 256 x F) */
std::atomic<uint64_t> g_cycles{ 0 }, g_compared{ 0 }, g_first_audio_cycle{ 0 };
std::atomic<int32_t> g_max_err{ 0 };
std::atomic<bool> g_synced{ false }, g_check_silence{ false }, g_silent{ true };
uint64_t g_sent = 0u;
uint64_t g_first_diff[5] = {}; /* cycle+1, sample, channel, sent index, ramp */

void buffer_switch(long idx, ASIOBool) {
    const uint64_t cy = g_cycles.load();
    /* inputs (channels 0..255 are g_bi[0..255]) */
    const int32_t *ramp = static_cast<const int32_t *>(g_bi[255].buffers[idx]);
    if (g_check_silence.load()) {
        for (int c = 0; c < 256; ++c) {
            const int32_t *p = static_cast<const int32_t *>(g_bi[static_cast<size_t>(c)].buffers[idx]);
            for (long i = 0; i < B; ++i) if (p[i] != 0) g_silent.store(false);
        }
    } else {
        int32_t me = g_max_err.load();
        uint64_t cmp = 0u;
        for (long i = 0; i < B; ++i) {
            const int32_t r = ramp[i] >> 8;
            if (!g_synced.load()) {
                if (r == 0) continue;
                g_synced.store(true);
                g_first_audio_cycle.store(cy);
            }
            const uint64_t s = static_cast<uint64_t>(r + 0x400000) & 0x7FFFFFu;
            const std::vector<int32_t> &R = g_loop[(s / F) % g_loop.size()];
            const uint32_t k = static_cast<uint32_t>(s % F);
            for (int c = 0; c < 255; ++c) {
                const int32_t got = static_cast<const int32_t *>(g_bi[static_cast<size_t>(c)].buffers[idx])[i] >> 8;
                const int32_t e = std::abs(got - R[static_cast<size_t>(c) * F + k]);
                if (e != 0 && me == 0 && g_first_diff[0] == 0u) {
                    g_first_diff[0] = cy + 1u; g_first_diff[1] = static_cast<uint64_t>(i); g_first_diff[2] = static_cast<uint64_t>(c);
                    g_first_diff[3] = s; g_first_diff[4] = static_cast<uint64_t>(static_cast<uint32_t>(r));
                }
                me = std::max(me, e);
            }
            ++cmp;
        }
        g_max_err.store(me);
        g_compared.fetch_add(cmp);
    }
    /* outputs (g_bi[256..511]) */
    for (long i = 0; i < B; ++i) {
        const uint64_t sa = g_sent + static_cast<uint64_t>(i);
        const std::vector<int32_t> &L = g_loop[(sa / F) % g_loop.size()];
        const uint32_t k = static_cast<uint32_t>(sa % F);
        for (int c = 0; c < 255; ++c) static_cast<int32_t *>(g_bi[256u + static_cast<size_t>(c)].buffers[idx])[i] = L[static_cast<size_t>(c) * F + k] << 8;
        static_cast<int32_t *>(g_bi[511].buffers[idx])[i] = (static_cast<int32_t>(sa & 0x7FFFFFu) - 0x400000) << 8;
    }
    g_sent += static_cast<uint64_t>(B);
    g_cycles.fetch_add(1u);
}
void rate_changed(ASIOSampleRate) {}
long asio_message(long sel, long val, void *, double *) {
    if (sel == kAsioSelectorSupported) return (val == kAsioResetRequest || val == kAsioEngineVersion) ? 1 : 0;
    if (sel == kAsioEngineVersion) return 2;
    return 0;
}
ASIOTime *switch_ti(ASIOTime *t, long idx, ASIOBool d) { buffer_switch(idx, d); return t; }
} /* namespace */

int main(int argc, char **argv) {
    if (argc < 2) { std::printf("usage: test_asio_bridge_shm <CrossLinkAsioV2.dll> [buffer]\n"); return 2; }
    if (argc >= 3) B = std::max(32L, std::min(2048L, std::atol(argv[2])));
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HMODULE dll = LoadLibraryA(argv[1]);
    CHECK(dll != nullptr, "LoadLibrary");
    if (dll == nullptr) return 1;
    using GetCo = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
    auto get = reinterpret_cast<GetCo>(reinterpret_cast<void *>(GetProcAddress(dll, "DllGetClassObject")));
    IClassFactory *cf = nullptr;
    CHECK(get != nullptr && SUCCEEDED(get(kClsid, IID_IClassFactory, reinterpret_cast<void **>(&cf))), "DllGetClassObject");
    IASIO *a = nullptr;
    CHECK(cf != nullptr && SUCCEEDED(cf->CreateInstance(nullptr, kClsid, reinterpret_cast<void **>(&a))), "CreateInstance(CLSID as IID)");
    if (a == nullptr) return 1;
    CHECK(a->init(nullptr) == ASIOTrue, "init");
    char name[32] = {};
    a->getDriverName(name);
    long ni = 0, no = 0, mn = 0, mx = 0, pf = 0, gr = 0;
    a->getChannels(&ni, &no);
    a->getBufferSize(&mn, &mx, &pf, &gr);
    ASIOChannelInfo ci{};
    ci.channel = 255;
    ci.isInput = ASIOTrue;
    a->getChannelInfo(&ci);
    const bool r48 = a->canSampleRate(48000.0) == ASE_OK, r96 = a->canSampleRate(96000.0) == ASE_OK, r441 = a->canSampleRate(44100.0) == ASE_OK;
    std::printf("ASIO_IDENTITY name=\"%s\" version=0x%lx in=%ld out=%ld type=%ld (Int32LSB=18) ch256_name=\"%s\" buffer min=%ld max=%ld pref=%ld gran=%ld rates 48k=%d 96k=%d 44.1k=%d\n",
                name, a->getDriverVersion(), ni, no, ci.type, ci.name, mn, mx, pf, gr, r48 ? 1 : 0, r96 ? 1 : 0, r441 ? 1 : 0);
    CHECK(ni == 256 && no == 256 && ci.type == ASIOSTInt32LSB && r48 && r96 && !r441, "identity");

    /* buffers: 256 inputs then 256 outputs */
    g_bi.resize(512u);
    for (int i = 0; i < 512; ++i) { g_bi[static_cast<size_t>(i)].isInput = i < 256 ? ASIOTrue : ASIOFalse; g_bi[static_cast<size_t>(i)].channelNum = i % 256; }
    static ASIOCallbacks cbs{ buffer_switch, rate_changed, asio_message, switch_ti };
    CHECK(a->setSampleRate(48000.0) == ASE_OK, "setSampleRate");
    CHECK(a->createBuffers(g_bi.data(), 512, B, &cbs) == ASE_OK, "createBuffers");
    for (uint32_t f = 0u; f < 9600u / F; ++f) g_loop.push_back(ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, 256u, F, 24u, f));

    /* 2. no engine: inputs silent (the bus may hold an old engine heartbeat: wait until it is stale) */
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    g_check_silence.store(true);
    CHECK(a->start() == ASE_OK, "start (no engine)");
    /* at least 16 IO cycles (300 ms holds only 7 cycles of 2048 frames) */
    std::this_thread::sleep_for(std::chrono::milliseconds(std::max(300L, 16L * B / 48L + 50L)));
    a->stop();
    g_check_silence.store(false);
    std::printf("ASIO_NO_ENGINE cycles=%llu inputs_silent=%d\n", static_cast<unsigned long long>(g_cycles.load()), g_silent.load() ? 1 : 0);
    CHECK(g_silent.load() && g_cycles.load() > 10u, "no-engine silence");

    /* 3. full chain */
    Engine eng;
    EngineConfig c{};
    c.mode = Mode::Duplex;
    c.channels = 256u;
    c.sample_rate = 48000u;
    c.quality = Quality::L0;
    c.fec = Fec::Raid6;
    c.buffer = BufferMode::Locked;
    c.buffer_ms = 12.0;
    c.asrc = AsrcMode::Bypass;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50217u;
    c.listen_port = 50217u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    CHECK(eng.start(c), "engine start");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ShmMapping bus;
    CHECK(bus.open(nullptr, false), "bus");
    g_cycles.store(0u);
    g_sent = 0u;
    CHECK(a->start() == ASE_OK, "start");
    uint64_t rxu0 = 0u, txo0 = 0u;
    bool marked = false;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!marked && g_synced.load() && bus.header() != nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100)); /* settle: the first bursts after the playout start */
            rxu0 = bus.header()->rx.underruns.load();
            txo0 = bus.header()->tx.overruns.load();
            marked = true;
        }
    }
    const uint64_t rxu = bus.header() != nullptr ? bus.header()->rx.underruns.load() - rxu0 : 0u;
    const uint64_t txo = bus.header() != nullptr ? bus.header()->tx.overruns.load() - txo0 : 0u;
    a->stop();
    const EngineStatus es = eng.status();
    eng.stop();
    const double first_ms = static_cast<double>(g_first_audio_cycle.load()) * static_cast<double>(B) / 48.0;
    std::printf("ASIO_CHAIN buffer=%ld asio_out -> SHM tx -> engine TX -> UDP 127.0.0.1:50217 -> engine RX (L0 LOCKED 12 ms RAID-6, ASRC bypass) -> SHM rx -> asio_in: "
                "cycles=%llu first_audio_at=%.1f ms compared_frames=%llu x 255 ch max_err=%d rx_complete=%llu/%llu engine_underruns=%llu "
                "shm_rx_underruns_after_settle=%llu shm_tx_overruns_after_settle=%llu sink_primes=%llu engine_state=\"%s\" cpu=%.1f%% ram=%.1f MB\n",
                B, static_cast<unsigned long long>(g_cycles.load()), first_ms, static_cast<unsigned long long>(g_compared.load()), g_max_err.load(),
                static_cast<unsigned long long>(es.rx_complete), static_cast<unsigned long long>(es.rx_frames), static_cast<unsigned long long>(es.rx_underruns),
                static_cast<unsigned long long>(rxu), static_cast<unsigned long long>(txo), static_cast<unsigned long long>(es.rx_sink_primes), state_name(es.state),
                es.cpu_pct, es.ram_mb);
    if (g_first_diff[0] != 0u)
        std::printf("ASIO_CHAIN_FIRST_DIFF cycle=%llu (first audio cycle %llu) sample=%llu ch=%llu sent_index=%llu ramp_raw=%lld\n",
                    static_cast<unsigned long long>(g_first_diff[0] - 1u), static_cast<unsigned long long>(g_first_audio_cycle.load()),
                    static_cast<unsigned long long>(g_first_diff[1]), static_cast<unsigned long long>(g_first_diff[2]),
                    static_cast<unsigned long long>(g_first_diff[3]), static_cast<long long>(static_cast<int32_t>(g_first_diff[4])));
    CHECK(g_synced.load() && g_compared.load() > 48000u * 7u && g_max_err.load() == 0, "chain max_err %d compared %llu", g_max_err.load(),
          static_cast<unsigned long long>(g_compared.load()));
    CHECK(rxu == 0u && txo == 0u, "xruns after settle rx %llu tx %llu", static_cast<unsigned long long>(rxu), static_cast<unsigned long long>(txo));
    bus.close();
    a->disposeBuffers();
    a->Release();
    cf->Release();
    std::printf("%s test_asio_bridge_shm failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
