/*
 * CrossLink ASIO (ULAC-256) v1.1.0 — Unified User-Mode ASIO Driver on CrossLink SHM Bus v2.1 (Windows x64).
 *
 *   Primary 256-ch COM CLSID:
 *     {3CB10CA0-2ABF-4844-96D9-44E98ECC55D5} -> "CrossLink ASIO (ULAC-256)" (256 In x 256 Out, 48 / 96 kHz, Int32LSB)
 *
 *   Legacy 64-ch Compatibility Proxy CLSIDs (served by the exact same CrossLinkAsioV2.dll over channels 0..63
 *   of CrossLink_Virtual_System so legacy DAW projects open without registering duplicate ASIO dropdown entries):
 *     {9C4E2A1B-7D3F-4E8A-B15C-2D8E4F6A7B90} -> "CrossLink Virtual ASIO"   (64 In x 64 Out)
 *     {8B9F1C2D-4E5A-4B7C-9D1E-6F2A3B4C5D6E} -> "LanVid Virtual ASIO"      (64 In x 64 Out)
 *
 * Own code on Win32 only; own IASIO declaration (cl_iasio.h), 0 Steinberg SDK files, 0 RT allocations, 0 RT locks.
 */
#include "cl_iasio.h"

#include "crosslink/cl_shm_map.hpp"

#include <avrt.h>
#include <mmsystem.h>
#include <olectl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

/* Primary 256x256 CLSID: {3CB10CA0-2ABF-4844-96D9-44E98ECC55D5} */
static const CLSID CLSID_CrossLinkAsioV2 = { 0x3cb10ca0, 0x2abf, 0x4844, { 0x96, 0xd9, 0x44, 0xe9, 0x8e, 0xcc, 0x55, 0xd5 } };
/* Legacy 64x64 CrossLinkASIO CLSID: {9C4E2A1B-7D3F-4E8A-B15C-2D8E4F6A7B90} */
static const CLSID CLSID_LegacyCrossLinkAsio = { 0x9c4e2a1b, 0x7d3f, 0x4e8a, { 0xb1, 0x5c, 0x2d, 0x8e, 0x4f, 0x6a, 0x7b, 0x90 } };
/* Legacy 64x64 LanVidASIO CLSID: {8B9F1C2D-4E5A-4B7C-9D1E-6F2A3B4C5D6E} */
static const CLSID CLSID_LegacyLanVidAsio = { 0x8b9f1c2d, 0x4e5a, 0x4b7c, { 0x9d, 0x1e, 0x6f, 0x2a, 0x3b, 0x4c, 0x5d, 0x6e } };

static const char *kDriverName      = "CrossLink ASIO (ULAC-256)";
static const char *kClsidStr        = "{3CB10CA0-2ABF-4844-96D9-44E98ECC55D5}";
static const char *kLegacyClClsid   = "{9C4E2A1B-7D3F-4E8A-B15C-2D8E4F6A7B90}";
static const char *kLegacyClName    = "CrossLink ASIO 64 (Matrix)";
static const char *kLegacyLvClsid   = "{8B9F1C2D-4E5A-4B7C-9D1E-6F2A3B4C5D6E}";
static const char *kLegacyLvName    = "LanVid Virtual ASIO";

static HMODULE g_module = nullptr;
static std::atomic<long> g_objects{ 0 }, g_locks{ 0 };

namespace {

using namespace crosslink;

constexpr long kMaxChannels = 256;
constexpr long kLegacyChannels = 64;
constexpr long kMinBuf = 32, kMaxBuf = 2048, kPrefBuf = 256;

int64_t qpc_ns() {
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t q = c.QuadPart / freq, r = c.QuadPart % freq;
    return q * 1000000000LL + (r * 1000000000LL) / freq;
}

void wait_until_ns(HANDLE timer, int64_t t) {
    const int64_t now = qpc_ns();
    if (t - now > 1500000LL) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>((t - now - 1000000LL) / 100LL);
        if (timer != nullptr && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
        else Sleep(static_cast<DWORD>((t - now) / 1000000LL - 1));
    }
    while (qpc_ns() < t) YieldProcessor();
}

class CrossLinkAsio final : public IASIO {
public:
    CrossLinkAsio(long ch_count, const CLSID &own_clsid, const char *drv_name)
        : ch_count_(std::clamp(ch_count, 2L, kMaxChannels)), own_clsid_(own_clsid), drv_name_(drv_name) {
        g_objects.fetch_add(1);
    }
    ~CrossLinkAsio() {
        stop();
        disposeBuffers();
        tap_.close();
        bus_.close();
        g_objects.fetch_sub(1);
    }

    /* IUnknown: ASIO hosts ask for the driver's own CLSID as the interface id */
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, own_clsid_) || IsEqualIID(riid, CLSID_CrossLinkAsioV2)) {
            *ppv = static_cast<IASIO *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long r = refs_.fetch_sub(1) - 1;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    ASIOBool init(void *) override {
        /* Multi-Probe Safe: NEVER mutate live SHM streaming fields (driver_channels / tx / heartbeat)
           during init(), so background probe instances from VB-Audio Matrix never disturb an active stream! */
        if (!bus_.open(nullptr, true)) { set_err("CrossLink SHM bus could not be opened"); return ASIOFalse; }
        (void)tap_.open_slot(CL_SHM_BROADCAST_TAP, false);
        h_ = bus_.header();
        const uint32_t er = h_->sample_rate.load(std::memory_order_acquire);
        if (engine_alive(*h_, qpc_ns()) && (er == 44100u || er == 48000u || er == 96000u)) rate_ = er;
        return ASIOTrue;
    }
    void getDriverName(char *name) override { std::snprintf(name, 32, "%s", drv_name_); }
    long getDriverVersion() override { return 0x00010200; /* 1.2.0 */ }
    void getErrorMessage(char *s) override { std::snprintf(s, 124, "%s", err_); }

    ASIOError start() override {
        if (cb_ == nullptr || bufsize_ == 0) return ASE_NotPresent;
        if (running_.load()) return ASE_OK;
        stop_.store(false);
        pos_ = 0u;
        if (h_ != nullptr) {
            h_->driver_channels.store(static_cast<uint32_t>(ch_count_), std::memory_order_release);
            h_->rx.read_pos.store(h_->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            h_->driver_io_running.fetch_or(1u, std::memory_order_acq_rel);
        }
        running_.store(true);
        th_ = std::thread([this] { io_main(); });
        return ASE_OK;
    }
    ASIOError stop() override {
        if (!running_.load()) return ASE_OK;
        stop_.store(true);
        if (th_.joinable()) th_.join();
        running_.store(false);
        if (h_ != nullptr) {
            /* Zero-Silence Guarantee: immediately clear heartbeat & flush TX ring so CrossLinkEngine
               never loops stale samples after Fairlight Live / VB-Matrix stops ASIO! */
            h_->driver_io_running.fetch_and(~1u, std::memory_order_acq_rel);
            h_->driver_heartbeat_ns.store(0, std::memory_order_release);
            h_->tx.read_pos.store(h_->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
        }
        return ASE_OK;
    }
    ASIOError getChannels(long *in, long *out) override {
        if (in != nullptr) *in = ch_count_;
        if (out != nullptr) *out = ch_count_;
        return ASE_OK;
    }
    ASIOError getLatencies(long *in, long *out) override {
        const long b = bufsize_ > 0 ? bufsize_ : kPrefBuf;
        if (in != nullptr) *in = b;
        if (out != nullptr) *out = b;
        return ASE_OK;
    }
    ASIOError getBufferSize(long *mn, long *mx, long *pref, long *gran) override {
        if (mn != nullptr) *mn = kMinBuf;
        if (mx != nullptr) *mx = kMaxBuf;
        if (pref != nullptr) *pref = kPrefBuf;
        if (gran != nullptr) *gran = -1; /* powers of two */
        return ASE_OK;
    }
    ASIOError canSampleRate(ASIOSampleRate r) override {
        return (r == 44100.0 || r == 48000.0 || r == 96000.0) ? ASE_OK : ASE_NoClock;
    }
    ASIOError getSampleRate(ASIOSampleRate *r) override {
        if (r == nullptr) return ASE_InvalidParameter;
        *r = static_cast<double>(rate_.load(std::memory_order_acquire));
        return ASE_OK;
    }
    ASIOError setSampleRate(ASIOSampleRate r) override {
        if (r == 0.0) return ASE_OK;
        if (r != 44100.0 && r != 48000.0 && r != 96000.0) return ASE_NoClock;
        const uint32_t nr = static_cast<uint32_t>(r);
        if (rate_.load(std::memory_order_acquire) == nr) return ASE_OK; /* no-op if already at rate */
        rate_.store(nr, std::memory_order_release);
        return ASE_OK;
    }
    ASIOError getClockSources(ASIOClockSource *c, long *n) override {
        if (c == nullptr || n == nullptr) return ASE_InvalidParameter;
        std::memset(c, 0, sizeof(*c));
        c->index = 0;
        c->associatedChannel = -1;
        c->associatedGroup = -1;
        c->isCurrentSource = ASIOTrue;
        std::snprintf(c->name, sizeof(c->name), "CrossLink (QPC)");
        *n = 1;
        return ASE_OK;
    }
    ASIOError setClockSource(long ref) override { return ref == 0 ? ASE_OK : ASE_InvalidParameter; }
    ASIOError getSamplePosition(ASIOSamples *sp, ASIOTimeStamp *ts) override {
        if (sp == nullptr || ts == nullptr) return ASE_InvalidParameter;
        const uint64_t p = cur_pos_.load(std::memory_order_acquire);
        const uint64_t t = static_cast<uint64_t>(cur_ns_.load(std::memory_order_acquire));
        sp->hi = static_cast<unsigned long>(p >> 32);
        sp->lo = static_cast<unsigned long>(p & 0xFFFFFFFFu);
        ts->hi = static_cast<unsigned long>(t >> 32);
        ts->lo = static_cast<unsigned long>(t & 0xFFFFFFFFu);
        return ASE_OK;
    }
    ASIOError getChannelInfo(ASIOChannelInfo *info) override {
        if (info == nullptr || info->channel < 0 || info->channel >= ch_count_) return ASE_InvalidParameter;
        info->isActive = active_[info->isInput ? 0 : 1][info->channel] ? ASIOTrue : ASIOFalse;
        info->channelGroup = 0;
        info->type = ASIOSTInt32LSB;
        if (info->isInput != ASIOFalse) {
            if (!tap_.is_open()) (void)tap_.open_slot(CL_SHM_BROADCAST_TAP, false);
            if (tap_.is_open() && tap_host_alive(*tap_.block(), qpc_ns())) {
                const char *tn = tap_.block()->ch_names[info->channel];
                const bool is_default = (tn[0] == 'C' && tn[1] == 'L' && tn[2] == ' ' &&
                                         tn[3] == 'C' && tn[4] == 'h' && tn[5] == ' ');
                if (tn[0] != '\0' && !is_default) {
                    std::snprintf(info->name, sizeof(info->name), "%.*s", 31, tn);
                    return ASE_OK;
                }
            }
        }
        std::snprintf(info->name, sizeof(info->name), "CL %s %ld", info->isInput ? "In" : "Out", info->channel + 1);
        return ASE_OK;
    }
    ASIOError createBuffers(ASIOBufferInfo *bi, long n, long size, ASIOCallbacks *cb) override {
        if (bi == nullptr || cb == nullptr || n <= 0 || size < kMinBuf || size > kMaxBuf) return ASE_InvalidParameter;
        if (running_.load()) return ASE_InvalidMode;
        disposeBuffers();
        mem_.assign(static_cast<size_t>(n) * 2u * static_cast<size_t>(size), 0);
        for (long i = 0; i < n; ++i) {
            if (bi[i].channelNum < 0 || bi[i].channelNum >= ch_count_) { disposeBuffers(); return ASE_InvalidParameter; }
            int32_t *b0 = mem_.data() + static_cast<size_t>(i) * 2u * static_cast<size_t>(size);
            bi[i].buffers[0] = b0;
            bi[i].buffers[1] = b0 + size;
            Buf b{ bi[i].isInput != ASIOFalse, bi[i].channelNum, { b0, b0 + size } };
            bufs_.push_back(b);
            active_[b.input ? 0 : 1][b.ch] = true;
        }
        scratch_.assign(static_cast<size_t>(ch_count_) * static_cast<size_t>(size), 0);
        for (auto &b : bufs_) {
            if (b.input) in_map_[b.ch] = &b;
            else out_map_[b.ch] = &b;
        }
        bufsize_ = size;
        cb_ = cb;
        time_info_ = cb->asioMessage != nullptr && cb->asioMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo, nullptr, nullptr) == 1 &&
                     cb->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1 && cb->bufferSwitchTimeInfo != nullptr;
        return ASE_OK;
    }
    ASIOError disposeBuffers() override {
        if (running_.load()) stop();
        bufs_.clear();
        mem_.clear();
        scratch_.clear();
        std::memset(in_map_, 0, sizeof(in_map_));
        std::memset(out_map_, 0, sizeof(out_map_));
        std::memset(active_, 0, sizeof(active_));
        bufsize_ = 0;
        cb_ = nullptr;
        return ASE_OK;
    }
    ASIOError controlPanel() override {
        char msg[420];
        const bool eng = h_ != nullptr && engine_alive(*h_, qpc_ns());
        std::snprintf(msg, sizeof(msg),
                      "%s\n\nCrossLink SHM bus v2.1: %s\nEngine (CrossLink Studio / crosslink_node): %s\nChannels: %ld In x %ld Out\nStream rate: %u Hz\nBuffer: %ld samples\n\n"
                      "Configure the session in CrossLink Studio.",
                      drv_name_, h_ != nullptr ? "connected" : "not available", eng ? "running" : "not running",
                      ch_count_, ch_count_, rate_.load(), bufsize_ > 0 ? bufsize_ : kPrefBuf);
        MessageBoxA(nullptr, msg, drv_name_, MB_OK | MB_ICONINFORMATION);
        return ASE_OK;
    }
    ASIOError future(long selector, void *) override {
        switch (selector) {
            case kAsioCanTimeInfo:
            case kAsioCanTimeCode:
            case kAsioCanReportOverload:
                return ASE_SUCCESS;
            default:
                return ASE_InvalidParameter;
        }
    }
    ASIOError outputReady() override { return ASE_NotPresent; }

private:
    struct Buf {
        bool input;
        long ch;
        int32_t *b[2];
    };

    void set_err(const char *s) { std::snprintf(err_, sizeof(err_), "%s", s); }

    void io_main() {
        timeBeginPeriod(1);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (mm != nullptr) AvSetMmThreadPriority(mm, AVRT_PRIORITY_CRITICAL);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer == nullptr) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        const long B = bufsize_;
        const long C = ch_count_;
        const uint32_t rate = rate_.load(std::memory_order_acquire);
        int64_t t0 = qpc_ns();
        uint64_t cycles = 0u;
        long idx = 0;
        ASIOTime tinfo{};
        while (!stop_.load(std::memory_order_acquire)) {
            const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(cycles) * B * 1e9 / rate);
            wait_until_ns(timer, due);
            const int64_t now = qpc_ns();
            if (now - due > 50000000LL) {
                t0 = now;
                cycles = 0u;
            }
            bool engine = false;
            if (h_ != nullptr) {
                h_->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
                h_->driver_heartbeat_ns.store(now, std::memory_order_release);
                h_->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
                h_->driver_io_frames.store(static_cast<uint32_t>(B), std::memory_order_relaxed);
                clock_publish(h_->clock, pos_, due, static_cast<int64_t>(4294967296.0 * 1e9 / rate));
                engine = engine_alive(*h_, now);
                /* Autonomous Clock Invariant: NEVER fire kAsioResetRequest into VB-Audio Matrix when
                   CrossLinkEngine restarts or pauses! Keep ticking smoothly with silence until engine returns. */
            }
            if (engine) {
                (void)ring_read(h_, h_->rx, static_cast<uint32_t>(C), static_cast<uint32_t>(B), [&](uint32_t c) -> int32_t * {
                    return in_map_[c] != nullptr ? in_map_[c]->b[idx] : nullptr;
                });
                for (long c = 0; c < C; ++c)
                    if (in_map_[c] != nullptr) {
                        int32_t *p = in_map_[c]->b[idx];
                        for (long i = 0; i < B; ++i) p[i] = static_cast<int32_t>(static_cast<uint32_t>(p[i]) << 8);
                    }
            } else {
                for (long c = 0; c < C; ++c)
                    if (in_map_[c] != nullptr) std::memset(in_map_[c]->b[idx], 0, static_cast<size_t>(B) * sizeof(int32_t));
                if (h_ != nullptr) h_->rx.read_pos.store(h_->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            }
            /* Zero all host output buffers BEFORE bufferSwitch so any channel the DAW (Fairlight Live /
               VB-Matrix) does not write to is guaranteed digital silence (0), never looping stale garbage! */
            for (long c = 0; c < C; ++c) {
                if (out_map_[c] != nullptr) std::memset(out_map_[c]->b[idx], 0, static_cast<size_t>(B) * sizeof(int32_t));
            }
            cur_pos_.store(pos_, std::memory_order_release);
            cur_ns_.store(due, std::memory_order_release);
            if (time_info_) {
                tinfo.timeInfo.speed = 1.0;
                tinfo.timeInfo.samplePosition.hi = static_cast<unsigned long>(pos_ >> 32);
                tinfo.timeInfo.samplePosition.lo = static_cast<unsigned long>(pos_ & 0xFFFFFFFFu);
                tinfo.timeInfo.systemTime.hi = static_cast<unsigned long>(static_cast<uint64_t>(due) >> 32);
                tinfo.timeInfo.systemTime.lo = static_cast<unsigned long>(static_cast<uint64_t>(due) & 0xFFFFFFFFu);
                tinfo.timeInfo.sampleRate = static_cast<double>(rate);
                tinfo.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid | kSpeedValid;
                cb_->bufferSwitchTimeInfo(&tinfo, idx, ASIOTrue);
            } else {
                cb_->bufferSwitch(idx, ASIOTrue);
            }
            if (engine) {
                for (long c = 0; c < C; ++c) {
                    int32_t *d = scratch_.data() + static_cast<size_t>(c) * static_cast<size_t>(B);
                    if (out_map_[c] != nullptr) {
                        const int32_t *p = out_map_[c]->b[idx];
                        for (long i = 0; i < B; ++i) d[i] = std::clamp<int32_t>(p[i] >> 8, -8388608, 8388607);
                    } else {
                        std::memset(d, 0, static_cast<size_t>(B) * sizeof(int32_t));
                    }
                }
                ring_write(h_, h_->tx, static_cast<uint32_t>(C), static_cast<uint32_t>(B),
                           [&](uint32_t c) -> const int32_t * { return scratch_.data() + static_cast<size_t>(c) * static_cast<size_t>(B); });
            }
            pos_ += static_cast<uint64_t>(B);
            ++cycles;
            idx ^= 1;
        }
        if (timer != nullptr) CloseHandle(timer);
        if (mm != nullptr) AvRevertMmThreadCharacteristics(mm);
        timeEndPeriod(1);
    }

    const long ch_count_;
    const CLSID own_clsid_;
    const char * const drv_name_;
    std::atomic<long> refs_{ 1 };
    ShmMapping bus_;
    TapMapping tap_;
    ClShmHeader *h_ = nullptr;
    std::atomic<uint32_t> rate_{ 48000u };
    long bufsize_ = 0;
    ASIOCallbacks *cb_ = nullptr;
    bool time_info_ = false;
    std::vector<int32_t> mem_, scratch_;
    std::vector<Buf> bufs_;
    Buf *in_map_[kMaxChannels] = {};
    Buf *out_map_[kMaxChannels] = {};
    bool active_[2][kMaxChannels] = {};
    std::thread th_;
    std::atomic<bool> running_{ false }, stop_{ false };
    uint64_t pos_ = 0u;
    std::atomic<uint64_t> cur_pos_{ 0u };
    std::atomic<int64_t> cur_ns_{ 0 };
    char err_[124] = "";
};

class ProfileFactory final : public IClassFactory {
public:
    constexpr ProfileFactory(long ch, const CLSID &clsid, const char *name)
        : ch_(ch), clsid_(clsid), name_(name) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (outer != nullptr) return CLASS_E_NOAGGREGATION;
        auto *d = new (std::nothrow) CrossLinkAsio(ch_, clsid_, name_);
        if (d == nullptr) return E_OUTOFMEMORY;
        const HRESULT hr = d->QueryInterface(riid, ppv);
        d->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) g_locks.fetch_add(1);
        else g_locks.fetch_sub(1);
        return S_OK;
    }

private:
    long ch_;
    CLSID clsid_;
    const char *name_;
};

ProfileFactory g_factory_v2(kMaxChannels, CLSID_CrossLinkAsioV2, kDriverName);
ProfileFactory g_factory_legacy_cl(kLegacyChannels, CLSID_LegacyCrossLinkAsio, kLegacyClName);
ProfileFactory g_factory_legacy_lv(kLegacyChannels, CLSID_LegacyLanVidAsio, kLegacyLvName);

LONG set_str(HKEY root, const char *path, const char *name, const char *value) {
    HKEY k = nullptr;
    LONG r = RegCreateKeyExA(root, path, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExA(k, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value), static_cast<DWORD>(std::strlen(value) + 1u));
    RegCloseKey(k);
    return r;
}

bool register_com_clsid(const char *clsid_str, const char *desc, const char *dll_path) {
    char key[200];
    std::snprintf(key, sizeof(key), "CLSID\\%s", clsid_str);
    if (set_str(HKEY_CLASSES_ROOT, key, nullptr, desc) != ERROR_SUCCESS) return false;
    std::snprintf(key, sizeof(key), "CLSID\\%s\\InprocServer32", clsid_str);
    if (set_str(HKEY_CLASSES_ROOT, key, nullptr, dll_path) != ERROR_SUCCESS) return false;
    if (set_str(HKEY_CLASSES_ROOT, key, "ThreadingModel", "Both") != ERROR_SUCCESS) return false;
    return true;
}

} /* namespace */

extern "C" {

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID *ppv) {
    if (IsEqualCLSID(clsid, CLSID_CrossLinkAsioV2))      return g_factory_v2.QueryInterface(riid, ppv);
    if (IsEqualCLSID(clsid, CLSID_LegacyCrossLinkAsio))  return g_factory_legacy_cl.QueryInterface(riid, ppv);
    if (IsEqualCLSID(clsid, CLSID_LegacyLanVidAsio))     return g_factory_legacy_lv.QueryInterface(riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() { return (g_objects.load() == 0 && g_locks.load() == 0) ? S_OK : S_FALSE; }

STDAPI DllRegisterServer() {
    char path[MAX_PATH];
    if (GetModuleFileNameA(g_module, path, MAX_PATH) == 0) return E_FAIL;

    /* 1. Register primary 256x256 COM CLSID + single unified HKLM\SOFTWARE\ASIO entry */
    if (!register_com_clsid(kClsidStr, kDriverName, path)) return SELFREG_E_CLASS;
    char key[200];
    std::snprintf(key, sizeof(key), "SOFTWARE\\ASIO\\%s", kDriverName);
    if (set_str(HKEY_LOCAL_MACHINE, key, "CLSID", kClsidStr) != ERROR_SUCCESS) return SELFREG_E_CLASS;
    if (set_str(HKEY_LOCAL_MACHINE, key, "Description", kDriverName) != ERROR_SUCCESS) return SELFREG_E_CLASS;

    /* 2. Register 64x64 VB-Audio Matrix compatible profile ("CrossLink ASIO 64 (Matrix)") on the same SHM bus */
    (void)register_com_clsid(kLegacyClClsid, kLegacyClName, path);
    std::snprintf(key, sizeof(key), "SOFTWARE\\ASIO\\%s", kLegacyClName);
    (void)set_str(HKEY_LOCAL_MACHINE, key, "CLSID", kLegacyClClsid);
    (void)set_str(HKEY_LOCAL_MACHINE, key, "Description", kLegacyClName);

    /* 3. Keep legacy LanVid CLSID redirected for old projects without adding extra dropdown clutter */
    (void)register_com_clsid(kLegacyLvClsid, kLegacyLvName, path);
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\CrossLink Virtual ASIO");
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\LanVid Virtual ASIO");
    return S_OK;
}

STDAPI DllUnregisterServer() {
    char key[200];
    std::snprintf(key, sizeof(key), "SOFTWARE\\ASIO\\%s", kDriverName);
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, key);
    for (const char *cs : { kClsidStr, kLegacyClClsid, kLegacyLvClsid }) {
        std::snprintf(key, sizeof(key), "CLSID\\%s\\InprocServer32", cs);
        RegDeleteKeyA(HKEY_CLASSES_ROOT, key);
        std::snprintf(key, sizeof(key), "CLSID\\%s", cs);
        RegDeleteKeyA(HKEY_CLASSES_ROOT, key);
    }
    return S_OK;
}

} /* extern "C" */
