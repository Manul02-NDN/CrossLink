/*
 * test_virtual_driver_abi_and_shm — loads the built CrossLinkAudio.driver the way coreaudiod does (CFPlugIn factory for
 * kAudioServerPlugInTypeUUID -> IUnknown -> QueryInterface(kAudioServerPlugInDriverInterfaceUUID)) into this user-space
 * test host with its own AudioServerPlugInHostInterface, then:
 *   1. ABI / object model: plug-in, 2 devices, 4 streams, names, UIDs, 256 ch and 2 ch formats, 48 / 96 kHz, rate change
 *   2. engine-closed behaviour: zero time stamps keep advancing, inputs render silence
 *   3. SHM path, 256 ch: engine-side ring writes -> driver ReadInput (Float32) -> back to 24-bit: max_err = 0; driver
 *      WriteMix -> SHM tx ring -> engine-side read: max_err = 0; System (2 ch) device: rx pair select + sys_tx ring
 *   4. full chain through CrossLinkEngine: driver output (256 ch L0, LOCKED 12 ms, RAID-6, ASRC bypass) -> SHM tx ->
 *      engine TX -> UDP 127.0.0.1 -> engine RX -> SHM rx -> driver input: max_err = 0 over the compared frames
 *   5. zero allocations in the driver's IO operations (malloc hooks on the IO thread during step 3 and 4)
 * argv[1] = path of CrossLinkAudio.driver
 */
#include "cl_engine.hpp"
#include "crosslink/cl_shm_map.hpp"
#include "test_signals.hpp"
#include "ulac_precise_timer.hpp"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <mach/mach_time.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CL_ASAN 1
#endif
#endif
#if defined(CL_ASAN)
extern "C" int __sanitizer_install_malloc_and_free_hooks(void (*m)(const volatile void *, size_t), void (*f)(const volatile void *));
#else
typedef void(malloc_logger_t)(uint32_t type, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t result, uint32_t skip);
extern "C" malloc_logger_t *malloc_logger;
#endif

using namespace crosslink;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); ++g_fail; } } while (0)

/* ---- allocation counter (IO thread only) ---- */
static std::atomic<uint64_t> g_allocs{0u};
static std::atomic<bool> g_count{false};
static pthread_t g_io_thread;
static void count_alloc() {
    if (g_count.load(std::memory_order_relaxed) && pthread_equal(pthread_self(), g_io_thread)) g_allocs.fetch_add(1u, std::memory_order_relaxed);
}
#if defined(CL_ASAN)
static void on_malloc(const volatile void *, size_t) { count_alloc(); }
static void on_free(const volatile void *) {}
static void install_hooks() { __sanitizer_install_malloc_and_free_hooks(on_malloc, on_free); }
static const char *hook_kind = "ASan malloc hooks";
#else
static void on_log(uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t) {
    if ((type & 2u) != 0u) count_alloc(); /* MALLOC_LOG_TYPE_ALLOCATE */
}
static void install_hooks() { malloc_logger = on_log; }
static const char *hook_kind = "libmalloc malloc_logger";
#endif

/* ---- fake host ---- */
static AudioServerPlugInDriverInterface **g_drv = nullptr;
static uint32_t g_props_changed = 0u, g_config_requests = 0u;
static OSStatus host_props(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *) { ++g_props_changed; return 0; }
static OSStatus host_copy(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *out) { *out = nullptr; return 0; }
static OSStatus host_write(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef) { return 0; }
static OSStatus host_delete(AudioServerPlugInHostRef, CFStringRef) { return 0; }
static OSStatus host_config(AudioServerPlugInHostRef, AudioObjectID dev, UInt64 action, void *info) {
    ++g_config_requests;
    /* coreaudiod stops IO, calls PerformDeviceConfigurationChange, restarts IO; the test host applies it at once */
    return (*g_drv)->PerformDeviceConfigurationChange(g_drv, dev, action, info);
}
static AudioServerPlugInHostInterface g_host = { host_props, host_copy, host_write, host_delete, host_config };

static UInt32 get_u32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    AudioObjectPropertyAddress a = { sel, scope, kAudioObjectPropertyElementMain };
    UInt32 v = 0u, sz = 0u;
    if ((*g_drv)->GetPropertyData(g_drv, obj, 0, &a, 0u, nullptr, sizeof(v), &sz, &v) != 0) return 0xFFFFFFFFu;
    return v;
}
static std::string get_str(AudioObjectID obj, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    CFStringRef s = nullptr;
    UInt32 sz = 0u;
    if ((*g_drv)->GetPropertyData(g_drv, obj, 0, &a, 0u, nullptr, sizeof(s), &sz, &s) != 0 || s == nullptr) return "";
    char b[256] = {};
    CFStringGetCString(s, b, sizeof(b), kCFStringEncodingUTF8);
    CFRelease(s);
    return b;
}
static std::vector<AudioObjectID> get_ids(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    AudioObjectPropertyAddress a = { sel, scope, kAudioObjectPropertyElementMain };
    UInt32 sz = 0u;
    if ((*g_drv)->GetPropertyDataSize(g_drv, obj, 0, &a, 0u, nullptr, &sz) != 0) return {};
    std::vector<AudioObjectID> v(sz / sizeof(AudioObjectID));
    if (v.empty()) return v;
    (*g_drv)->GetPropertyData(g_drv, obj, 0, &a, 0u, nullptr, sz, &sz, v.data());
    v.resize(sz / sizeof(AudioObjectID));
    return v;
}
static AudioStreamBasicDescription get_fmt(AudioObjectID stream) {
    AudioObjectPropertyAddress a = { kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioStreamBasicDescription f{};
    UInt32 sz = 0u;
    (*g_drv)->GetPropertyData(g_drv, stream, 0, &a, 0u, nullptr, sizeof(f), &sz, &f);
    return f;
}
static Float64 get_rate(AudioObjectID dev) {
    AudioObjectPropertyAddress a = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    Float64 r = 0.0;
    UInt32 sz = 0u;
    (*g_drv)->GetPropertyData(g_drv, dev, 0, &a, 0u, nullptr, sizeof(r), &sz, &r);
    return r;
}
static OSStatus set_rate(AudioObjectID dev, Float64 r) {
    AudioObjectPropertyAddress a = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    return (*g_drv)->SetPropertyData(g_drv, dev, 0, &a, 0u, nullptr, sizeof(r), &r);
}

static inline int32_t f2i(float x) { return static_cast<int32_t>(lrintf(x * 8388608.0f)); }
static inline float i2f(int32_t v) { return static_cast<float>(v) * (1.0f / 8388608.0f); }

/* one IO cycle of a device: zero time stamp + the operations the driver does */
static void io_cycle(AudioObjectID dev, AudioObjectID in_s, AudioObjectID out_s, UInt32 frames, float *in_buf, float *out_buf) {
    Float64 st = 0.0; UInt64 ht = 0u, seed = 0u;
    (*g_drv)->GetZeroTimeStamp(g_drv, dev, 1u, &st, &ht, &seed);
    AudioServerPlugInIOCycleInfo ci{};
    ci.mIOCycleCounter = 0u;
    ci.mNominalIOBufferFrameSize = frames;
    if (out_buf != nullptr) {
        (*g_drv)->BeginIOOperation(g_drv, dev, 1u, kAudioServerPlugInIOOperationWriteMix, frames, &ci);
        (*g_drv)->DoIOOperation(g_drv, dev, out_s, 1u, kAudioServerPlugInIOOperationWriteMix, frames, &ci, out_buf, nullptr);
        (*g_drv)->EndIOOperation(g_drv, dev, 1u, kAudioServerPlugInIOOperationWriteMix, frames, &ci);
    }
    if (in_buf != nullptr) {
        (*g_drv)->BeginIOOperation(g_drv, dev, 1u, kAudioServerPlugInIOOperationReadInput, frames, &ci);
        (*g_drv)->DoIOOperation(g_drv, dev, in_s, 1u, kAudioServerPlugInIOOperationReadInput, frames, &ci, in_buf, nullptr);
        (*g_drv)->EndIOOperation(g_drv, dev, 1u, kAudioServerPlugInIOOperationReadInput, frames, &ci);
    }
}

static int64_t mono_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static uint32_t B = 48u; /* chain test IO buffer (samples per cycle) */

int main(int argc, char **argv) {
    if (argc < 2) { std::printf("usage: test_virtual_driver_abi_and_shm <CrossLinkAudio.driver> [io_buffer_frames 32..2048, default 48]\n"); return 2; }
    B = argc >= 3 ? static_cast<uint32_t>(std::max(32, std::min(2048, std::atoi(argv[2])))) : 48u;
    g_io_thread = pthread_self();
    install_hooks();

    /* ---- load like coreaudiod: CFPlugIn -> factory for kAudioServerPlugInTypeUUID ---- */
    CFStringRef path = CFStringCreateWithCString(nullptr, argv[1], kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(nullptr, path, kCFURLPOSIXPathStyle, true);
    CFPlugInRef plug = CFPlugInCreate(nullptr, url);
    CHECK(plug != nullptr, "CFPlugInCreate");
    if (plug == nullptr) return 1;
    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plug);
    CHECK(factories != nullptr && CFArrayGetCount(factories) == 1, "factories for kAudioServerPlugInTypeUUID");
    if (factories == nullptr || CFArrayGetCount(factories) < 1) return 1;
    auto factory = static_cast<CFUUIDRef>(CFArrayGetValueAtIndex(factories, 0));
    IUnknownVTbl **unk = static_cast<IUnknownVTbl **>(CFPlugInInstanceCreate(nullptr, factory, kAudioServerPlugInTypeUUID));
    CHECK(unk != nullptr, "CFPlugInInstanceCreate");
    if (unk == nullptr) return 1;
    void *iface = nullptr;
    const HRESULT qr = (*unk)->QueryInterface(unk, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), &iface);
    CHECK(qr == S_OK && iface != nullptr, "QueryInterface(DriverInterface)");
    g_drv = static_cast<AudioServerPlugInDriverInterface **>(iface);
    CHECK((*g_drv)->Initialize(g_drv, &g_host) == 0, "Initialize");
    std::printf("DRV_LOAD factory=1 QueryInterface=S_OK Initialize=0 (CFPlugIn path, %s)\n", argv[1]);

    /* ---- 1. object model ---- */
    const auto devs = get_ids(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList);
    CHECK(devs.size() == 2u, "device count %zu", devs.size());
    if (devs.size() != 2u) return 1;
    const AudioObjectID dm = devs[0], ds = devs[1];
    const std::string nm = get_str(dm, kAudioObjectPropertyName), ns = get_str(ds, kAudioObjectPropertyName);
    CHECK(nm == "CrossLink Virtual Audio" && ns == "CrossLink System (2 ch)", "names '%s' '%s'", nm.c_str(), ns.c_str());
    const auto sm_in = get_ids(dm, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
    const auto sm_out = get_ids(dm, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    const auto ss_in = get_ids(ds, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
    const auto ss_out = get_ids(ds, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    CHECK(sm_in.size() == 1u && sm_out.size() == 1u && ss_in.size() == 1u && ss_out.size() == 1u, "stream lists");
    if (sm_in.size() != 1u || sm_out.size() != 1u || ss_in.size() != 1u || ss_out.size() != 1u) return 1;
    const AudioStreamBasicDescription fm = get_fmt(sm_in[0]), fs = get_fmt(ss_out[0]);
    CHECK(fm.mChannelsPerFrame == 256u && fs.mChannelsPerFrame == 2u && fm.mBitsPerChannel == 32u && (fm.mFormatFlags & kAudioFormatFlagIsFloat) != 0u,
          "formats %u/%u", fm.mChannelsPerFrame, fs.mChannelsPerFrame);
    CHECK(get_u32(sm_in[0], kAudioStreamPropertyDirection) == 1u && get_u32(sm_out[0], kAudioStreamPropertyDirection) == 0u, "directions");
    CHECK(get_u32(dm, kAudioDevicePropertyTransportType) == kAudioDeviceTransportTypeVirtual, "transport type");
    CHECK(get_u32(ds, kAudioDevicePropertyDeviceCanBeDefaultDevice) == 1u, "system device can be default");
    std::printf("DRV_OBJECTS devices=2 '%s' (in %u ch / out %u ch) '%s' (in %u ch / out %u ch) uid='%s' '%s' zts_period=%u\n", nm.c_str(),
                fm.mChannelsPerFrame, get_fmt(sm_out[0]).mChannelsPerFrame, ns.c_str(), get_fmt(ss_in[0]).mChannelsPerFrame, fs.mChannelsPerFrame,
                get_str(dm, kAudioDevicePropertyDeviceUID).c_str(), get_str(ds, kAudioDevicePropertyDeviceUID).c_str(),
                get_u32(dm, kAudioDevicePropertyZeroTimeStampPeriod));
    /* rates */
    CHECK(set_rate(dm, 96000.0) == 0 && get_rate(dm) == 96000.0 && get_fmt(sm_in[0]).mSampleRate == 96000.0, "rate 96k");
    CHECK(set_rate(dm, 44100.0) != 0, "44.1 kHz must be refused");
    CHECK(set_rate(dm, 48000.0) == 0 && get_rate(dm) == 48000.0, "rate 48k");
    std::printf("DRV_RATES 48000/96000 accepted, 44100 refused, config_requests=%u\n", g_config_requests);

    /* ---- engine side of the bus (the driver created it in Initialize) ---- */
    ShmMapping bus;
    CHECK(bus.open(nullptr, false), "SHM bus not created by the driver");
    ClShmHeader *h = bus.header();
    if (h == nullptr) return 1;

    /* ---- 2. engine closed: time stamps advance, input is silent ---- */
    h->engine_heartbeat_ns.store(0);
    CHECK((*g_drv)->StartIO(g_drv, dm, 1u) == 0 && (*g_drv)->StartIO(g_drv, ds, 1u) == 0, "StartIO");
    constexpr UInt32 F = 48u;
    std::vector<float> in256(256u * F), out256(256u * F), in2(2u * F), out2(2u * F);
    Float64 st0 = 0.0, st1 = 0.0; UInt64 ht = 0u, seed = 0u;
    (*g_drv)->GetZeroTimeStamp(g_drv, dm, 1u, &st0, &ht, &seed);
    std::this_thread::sleep_for(std::chrono::milliseconds(400)); /* > one zero time stamp period (341 ms) */
    (*g_drv)->GetZeroTimeStamp(g_drv, dm, 1u, &st1, &ht, &seed);
    std::fill(in256.begin(), in256.end(), 1.0f);
    io_cycle(dm, sm_in[0], sm_out[0], F, in256.data(), nullptr);
    bool silent = true;
    for (float x : in256) silent = silent && x == 0.0f;
    CHECK(st1 > st0 && silent, "engine closed: st %.0f -> %.0f silent=%d", st0, st1, silent ? 1 : 0);
    std::printf("DRV_NO_ENGINE zero_ts %.0f -> %.0f (clock runs on its own), input silent=%d\n", st0, st1, silent ? 1 : 0);

    /* ---- 3. SHM path, 256 ch, bit-exact (the engine side starts reading at the producers' positions) ---- */
    h->engine_heartbeat_ns.store(mono_ns());
    h->tx.read_pos.store(h->tx.write_pos.load());
    h->sys_tx.read_pos.store(h->sys_tx.write_pos.load());
    std::vector<int32_t> ref(256u * F), back(256u * F);
    int32_t max_err_in = 0, max_err_out = 0, max_err_sys = 0;
    uint64_t frames_in = 0u, frames_out = 0u;
    std::vector<std::vector<int32_t>> sigs(200u);
    for (uint32_t f = 0u; f < 200u; ++f) sigs[f] = ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, 256u, F, 24u, f);
    g_allocs.store(0u);
    g_count.store(true);
    for (uint32_t f = 0u; f < 2000u; ++f) {
        h->engine_heartbeat_ns.store(mono_ns());
        std::memcpy(ref.data(), sigs[f % 200u].data(), ref.size() * 4u);
        /* engine -> rx ring -> driver input */
        ring_write(h, h->rx, 256u, F, [&](uint32_t c) -> const int32_t * { return ref.data() + c * F; });
        io_cycle(dm, sm_in[0], sm_out[0], F, in256.data(), nullptr);
        for (uint32_t i = 0u; i < F; ++i)
            for (uint32_t c = 0u; c < 256u; ++c) max_err_in = std::max(max_err_in, std::abs(f2i(in256[i * 256u + c]) - ref[c * F + i]));
        frames_in += F;
        /* driver output -> tx ring -> engine */
        for (uint32_t i = 0u; i < F; ++i) for (uint32_t c = 0u; c < 256u; ++c) out256[i * 256u + c] = i2f(ref[c * F + i]);
        io_cycle(dm, sm_in[0], sm_out[0], F, nullptr, out256.data());
        (void)ring_read(h, h->tx, 256u, F, [&](uint32_t c) { return back.data() + c * F; });
        for (size_t k = 0u; k < back.size(); ++k) max_err_out = std::max(max_err_out, std::abs(back[k] - ref[k]));
        frames_out += F;
    }
    g_count.store(false);
    const uint64_t allocs3 = g_allocs.load();
    CHECK(max_err_in == 0 && max_err_out == 0, "SHM 256 ch max_err in=%d out=%d", max_err_in, max_err_out);
    std::printf("DRV_SHM_256 frames_in=%llu frames_out=%llu max_err_in=%d max_err_out=%d (Float32 <-> 24-bit exact) io_allocations=%llu (%s)\n",
                static_cast<unsigned long long>(frames_in), static_cast<unsigned long long>(frames_out), max_err_in, max_err_out,
                static_cast<unsigned long long>(allocs3), hook_kind);
    /* System (2 ch): rx pair 5-6 while the Multitrack device is stopped (the System device consumes the ring) */
    (*g_drv)->StopIO(g_drv, dm, 1u);
    h->sys_in_first.store(4u);
    h->rx.read_pos.store(h->rx.write_pos.load());
    for (uint32_t f = 0u; f < 100u; ++f) {
        for (uint32_t c = 0u; c < 256u; ++c) for (uint32_t i = 0u; i < F; ++i) ref[c * F + i] = static_cast<int32_t>((c + 1u) * 1000u + f * F + i);
        ring_write(h, h->rx, 256u, F, [&](uint32_t c) -> const int32_t * { return ref.data() + c * F; });
        io_cycle(ds, ss_in[0], ss_out[0], F, in2.data(), nullptr);
        for (uint32_t i = 0u; i < F; ++i) for (uint32_t c = 0u; c < 2u; ++c) max_err_sys = std::max(max_err_sys, std::abs(f2i(in2[i * 2u + c]) - ref[(4u + c) * F + i]));
        for (uint32_t i = 0u; i < F; ++i) for (uint32_t c = 0u; c < 2u; ++c) out2[i * 2u + c] = i2f(static_cast<int32_t>(c * 77777u + f * F + i));
        io_cycle(ds, ss_in[0], ss_out[0], F, nullptr, out2.data());
        std::vector<int32_t> sb(2u * F);
        (void)ring_read(h, h->sys_tx, 2u, F, [&](uint32_t c) { return sb.data() + c * F; });
        for (uint32_t i = 0u; i < F; ++i) for (uint32_t c = 0u; c < 2u; ++c) max_err_sys = std::max(max_err_sys, std::abs(sb[c * F + i] - static_cast<int32_t>(c * 77777u + f * F + i)));
    }
    CHECK(max_err_sys == 0, "system device max_err=%d", max_err_sys);
    std::printf("DRV_SYSTEM_2CH input=rx ch 5-6 output=sys_tx frames=%u max_err=%d\n", 100u * F, max_err_sys);
    (*g_drv)->StopIO(g_drv, ds, 1u);
    h->sys_in_first.store(0u);
    bus.close();

    /* ---- 4. full chain through CrossLinkEngine (UDP loopback) ---- */
    CHECK((*g_drv)->StartIO(g_drv, dm, 1u) == 0, "StartIO multi");
    Engine eng;
    EngineConfig c{};
    c.mode = Mode::Duplex;
    c.channels = 256u;
    c.sample_rate = 48000u;
    c.quality = Quality::L0;
    c.fec = Fec::Raid6;
    c.buffer = BufferMode::Locked;
    c.buffer_ms = 12.0;
    c.asrc = AsrcMode::Bypass; /* bit-exact chain: no resampling */
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50217u;
    c.listen_port = 50217u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    CHECK(eng.start(c), "engine start");
    /* driver IO in real time: 1 ms cycles for 8 s; output = StudioHarmonicMix on ch 1..255 + frame counter ramp on ch 256 */
    const uint32_t LF = 9600u / F;
    std::vector<std::vector<int32_t>> loop(LF);
    for (uint32_t f = 0u; f < LF; ++f) loop[f] = ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, 256u, F, 24u, f);
    std::vector<float> inB(256u * B), outB(256u * B);
    uint64_t compared = 0u, sync_frame = 0u;
    int32_t max_err_chain = 0;
    bool synced = false;
    /* the IO thread runs like coreaudiod's: real-time (time-constraint) policy, deadline timer */
    ulac::hal::promote_current_thread_rt(true);
    ShmMapping bus2;
    CHECK(bus2.open(nullptr, false), "bus reopen");
    uint64_t rx_under0 = bus2.header() != nullptr ? bus2.header()->rx.underruns.load() : 0u;
    uint64_t tx_over0 = bus2.header() != nullptr ? bus2.header()->tx.overruns.load() : 0u;
    uint64_t rx_under_startup = 0u, tx_over_startup = 0u;
    int64_t t = ulac::net::monotonic_time_ns();
    g_allocs.store(0u);
    g_count.store(true);
    /* IO buffer of B samples per cycle (coreaudiod / ASIO hosts use 32..2048; default 48 = 1 ms) */
    const uint32_t cycles = static_cast<uint32_t>(8000ull * F / B);
    for (uint32_t cy = 0u; cy < cycles; ++cy) {
        for (uint32_t i = 0u; i < B; ++i) {
            const uint64_t sa = static_cast<uint64_t>(cy) * B + i; /* absolute sample index sent */
            const std::vector<int32_t> &L = loop[(sa / F) % LF];
            const uint32_t k = static_cast<uint32_t>(sa % F);
            for (uint32_t c2 = 0u; c2 < 255u; ++c2) outB[i * 256u + c2] = i2f(L[c2 * F + k]);
            outB[i * 256u + 255u] = i2f(static_cast<int32_t>(sa & 0x7FFFFFu) - 0x400000);
        }
        io_cycle(dm, sm_in[0], sm_out[0], B, inB.data(), outB.data());
        /* input: locate the ramp, then compare every channel against what was sent */
        for (uint32_t i = 0u; i < B; ++i) {
            const int32_t ramp = f2i(inB[i * 256u + 255u]);
            if (!synced) {
                if (ramp == 0) continue;
                synced = true;
                sync_frame = static_cast<uint64_t>(cy) * B / F;
                /* ring under/overruns before the first audio frame are the start-up (engine RX not producing yet) */
                if (bus2.header() != nullptr) {
                    rx_under_startup = bus2.header()->rx.underruns.load() - rx_under0;
                    tx_over_startup = bus2.header()->tx.overruns.load() - tx_over0;
                    rx_under0 = bus2.header()->rx.underruns.load();
                    tx_over0 = bus2.header()->tx.overruns.load();
                }
            }
            const uint64_t sidx = static_cast<uint64_t>(ramp + 0x400000) & 0x7FFFFFu;
            const std::vector<int32_t> &R = loop[(sidx / F) % LF];
            const uint32_t k = static_cast<uint32_t>(sidx % F);
            for (uint32_t c2 = 0u; c2 < 255u; ++c2) {
                const int32_t e = std::abs(f2i(inB[i * 256u + c2]) - R[c2 * F + k]);
                if (e != 0 && max_err_chain == 0)
                    std::printf("DRV_CHAIN_FIRST_DIFF cycle=%u i=%u ch=%u sent_index=%llu got=%d want=%d\n", cy, i, c2, static_cast<unsigned long long>(sidx), f2i(inB[i * 256u + c2]), R[c2 * F + k]);
                max_err_chain = std::max(max_err_chain, e);
            }
            ++compared;
        }
        t += static_cast<int64_t>(B) * 1000000000LL / 48000LL;
        ulac::hal::precise_wait_until(t);
    }
    g_count.store(false);
    const uint64_t allocs4 = g_allocs.load();
    const EngineStatus es = eng.status();
    const uint64_t rx_under = bus2.header() != nullptr ? bus2.header()->rx.underruns.load() - rx_under0 : 0u;
    const uint64_t tx_over = bus2.header() != nullptr ? bus2.header()->tx.overruns.load() - tx_over0 : 0u;
    bus2.close();
    eng.stop();
    (*g_drv)->StopIO(g_drv, dm, 1u);
    CHECK(synced && compared > 48000u * 5u && max_err_chain == 0, "chain synced=%d compared=%llu max_err=%d", synced ? 1 : 0,
          static_cast<unsigned long long>(compared), max_err_chain);
    CHECK(allocs3 == 0u && allocs4 == 0u, "driver IO allocations %llu / %llu", static_cast<unsigned long long>(allocs3), static_cast<unsigned long long>(allocs4));
    std::printf("DRV_CHAIN driver_out -> SHM tx -> engine TX -> UDP 127.0.0.1:50217 -> engine RX (L0 LOCKED 12 ms RAID-6, ASRC bypass) -> SHM rx -> driver_in: "
                "io_buffer=%u first_audio_at=%llu ms compared_frames=%llu x 255 ch max_err=%d rx_complete=%llu/%llu underruns=%llu engine_state=\"%s\" io_allocations=%llu shm_rx_underruns_after_first_audio=%llu shm_tx_overruns_after_first_audio=%llu (start-up: %llu / %llu) sink_primes=%llu\n",
                B, static_cast<unsigned long long>(sync_frame), static_cast<unsigned long long>(compared), max_err_chain,
                static_cast<unsigned long long>(es.rx_complete), static_cast<unsigned long long>(es.rx_frames), static_cast<unsigned long long>(es.rx_underruns),
                state_name(es.state), static_cast<unsigned long long>(allocs4), static_cast<unsigned long long>(rx_under), static_cast<unsigned long long>(tx_over),
                static_cast<unsigned long long>(rx_under_startup), static_cast<unsigned long long>(tx_over_startup), static_cast<unsigned long long>(es.rx_sink_primes));
    CHECK(rx_under == 0u && tx_over == 0u, "SHM ring xruns after the first audio frame: rx underruns %llu tx overruns %llu",
          static_cast<unsigned long long>(rx_under), static_cast<unsigned long long>(tx_over));
    std::printf("%s test_virtual_driver_abi_and_shm failures=%d\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
