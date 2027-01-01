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
#include <array>
#include <atomic>
#include <cmath>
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
constexpr long kMinBuf = 128, kMaxBuf = 2048, kPrefBuf = 256;
constexpr long kXfadeSamples = 240; /* 5.0 ms cosine crossfade @ 48 kHz (0 clicks on self-healing recenter) */
constexpr double kMaxClockTrimPpm = 300.0;

/* Precomputed once at DLL load (0 FP trig in RT callback!) */
const std::array<int32_t, kXfadeSamples> &cos_xfade_q15() {
    static const std::array<int32_t, kXfadeSamples> tbl = [] {
        std::array<int32_t, kXfadeSamples> a{};
        constexpr double kPi = 3.14159265358979323846;
        for (long i = 0; i < kXfadeSamples; ++i) {
            /* w_new goes smoothly from 0 -> 32768 via raised cosine */
            const double t = (static_cast<double>(i) + 0.5) / static_cast<double>(kXfadeSamples);
            const double w_new = 0.5 * (1.0 - std::cos(kPi * t));
            a[static_cast<size_t>(i)] = static_cast<int32_t>(std::clamp(std::lround(w_new * 32768.0), 0L, 32768L));
        }
        return a;
    }();
    return tbl;
}

uint64_t target_rx_cushion_frames(long asio_buf, uint32_t hw_period) {
    const uint64_t b = static_cast<uint64_t>(std::max(128L, asio_buf));
    const uint64_t want = std::max<uint64_t>(2ULL * b + static_cast<uint64_t>(hw_period),
                                             std::max<uint64_t>(960ULL, b + 288ULL));
    return std::min<uint64_t>(want, 3072ULL);
}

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
        mtx_.close();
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
        (void)mtx_.open_slot(CL_SHM_ASIO_MULTI_TX, true);
        (void)tap_.open_slot(CL_SHM_BROADCAST_TAP, false);
        (void)cos_xfade_q15(); /* materialize lookup table off RT thread */
        h_ = bus_.header();
        const uint32_t er = h_->sample_rate.load(std::memory_order_acquire);
        if (engine_alive(*h_, qpc_ns()) && (er == 44100u || er == 48000u || er == 96000u)) rate_ = er;
        return ASIOTrue;
    }
    void getDriverName(char *name) override { std::snprintf(name, 32, "%s", drv_name_); }
    long getDriverVersion() override { return 0x00010300; /* 1.3.0 Multi-Host PI-PLL */ }
    void getErrorMessage(char *s) override { std::snprintf(s, 124, "%s", err_); }

    ASIOError start() override {
        if (cb_ == nullptr || bufsize_ == 0) return ASE_NotPresent;
        if (running_.load()) return ASE_OK;
        stop_.store(false);
        pos_ = 0u;
        local_rx_seq_ = 0u;
        xfade_old_seq_ = 0u;
        xfade_pos_ = kXfadeSamples;
        rx_seq_init_ = false;
        align_pulsed_ = false;
        seen_engine_pid_ = 0u;
        std::memset(last_rx_sample_, 0, sizeof(last_rx_sample_));

        const int64_t now = qpc_ns();
        inst_id_ = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^ static_cast<uint64_t>(now);
        lease_slot_ = acquire_client_lease(now);

        if (h_ != nullptr) {
            const uint32_t bit = (lease_slot_ >= 0 && lease_slot_ < 4) ? (1u << static_cast<unsigned>(lease_slot_)) : 1u;
            if (lease_slot_ <= 0) {
                h_->driver_channels.store(static_cast<uint32_t>(ch_count_), std::memory_order_release);
                h_->tx.read_pos.store(h_->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            } else {
                /* Keep driver_channels as max across simultaneous clients */
                uint32_t cur_ch = h_->driver_channels.load(std::memory_order_relaxed);
                while (static_cast<uint32_t>(ch_count_) > cur_ch &&
                       !h_->driver_channels.compare_exchange_weak(cur_ch, static_cast<uint32_t>(ch_count_), std::memory_order_acq_rel)) {}
                if (lease_slot_ == 1 && mtx_.is_open()) {
                    ClShmRing &r1 = mtx_.block()->sub1_ring;
                    r1.read_pos.store(r1.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                }
            }
            h_->active_client_mask.fetch_or(bit, std::memory_order_acq_rel);
            h_->driver_io_running.fetch_or(bit, std::memory_order_acq_rel);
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
        const uint32_t bit = (lease_slot_ >= 0 && lease_slot_ < 4) ? (1u << static_cast<unsigned>(lease_slot_)) : 1u;
        release_client_lease();
        if (h_ != nullptr) {
            /* Multi-Host Safe Stop: only clear global heartbeat & flush TX ring of THIS client's subslot! */
            h_->active_client_mask.fetch_and(~bit, std::memory_order_acq_rel);
            const uint32_t prev_run = h_->driver_io_running.fetch_and(~bit, std::memory_order_acq_rel);
            if (lease_slot_ <= 0) {
                h_->tx.read_pos.store(h_->tx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            } else if (lease_slot_ == 1 && mtx_.is_open()) {
                ClShmRing &r1 = mtx_.block()->sub1_ring;
                r1.read_pos.store(r1.write_pos.load(std::memory_order_acquire), std::memory_order_release);
            }
            if ((prev_run & ~bit) == 0u) {
                h_->driver_heartbeat_ns.store(0, std::memory_order_release);
            }
        }
        lease_slot_ = -1;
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
        if (bi == nullptr || cb == nullptr || n <= 0 || size < 32L || size > kMaxBuf) return ASE_InvalidParameter;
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

    int acquire_client_lease(int64_t now_ns) {
        if (!mtx_.is_open() && !mtx_.open_slot(CL_SHM_ASIO_MULTI_TX, true)) return 0;
        ClAsioMultiTxBlock *mb = mtx_.block();
        for (uint32_t s = 0u; s < CL_MULTI_TX_LEASES; ++s) {
            ClShmClientLease &L = mb->leases[s];
            uint32_t st = L.active.load(std::memory_order_acquire);
            const int64_t hb = L.heartbeat_ns.load(std::memory_order_acquire);
            const bool stale = (st != 0u) && (hb == 0 || (now_ns - hb) >= CL_SHM_STALE_NS);
            if (st == 0u || stale) {
                if (L.active.compare_exchange_strong(st, 1u, std::memory_order_acq_rel)) {
                    L.pid.store(static_cast<uint32_t>(GetCurrentProcessId()), std::memory_order_relaxed);
                    L.instance_id.store(inst_id_, std::memory_order_relaxed);
                    L.io_frames.store(static_cast<uint32_t>(bufsize_), std::memory_order_relaxed);
                    L.channels.store(static_cast<uint32_t>(ch_count_), std::memory_order_relaxed);
                    L.mask_valid.store(0u, std::memory_order_relaxed);
                    for (uint32_t g = 0u; g < CL_SHM_MAX_CH / 64u; ++g) L.active_tx_mask[g].store(0ULL, std::memory_order_relaxed);
                    L.heartbeat_ns.store(now_ns, std::memory_order_release);
                    L.active.store(2u, std::memory_order_release);
                    return static_cast<int>(s);
                }
            }
        }
        return -1; /* > 4 concurrent ASIO hosts: cursorless RX-only observer */
    }

    void release_client_lease() {
        if (lease_slot_ < 0 || lease_slot_ >= static_cast<int>(CL_MULTI_TX_LEASES) || !mtx_.is_open()) return;
        ClShmClientLease &L = mtx_.block()->leases[lease_slot_];
        if (L.instance_id.load(std::memory_order_acquire) == inst_id_) {
            L.mask_valid.store(0u, std::memory_order_relaxed);
            for (uint32_t g = 0u; g < CL_SHM_MAX_CH / 64u; ++g) L.active_tx_mask[g].store(0ULL, std::memory_order_relaxed);
            L.heartbeat_ns.store(0, std::memory_order_relaxed);
            L.active.store(0u, std::memory_order_release);
        }
    }

    bool primary_lease_is_me(int64_t now_ns) const {
        if (lease_slot_ == 0) return true;
        if (!mtx_.is_open()) return lease_slot_ <= 0;
        /* If Lease 0 is not active, the lowest active lease maintains rx.read_pos watermark & clock */
        for (int s = 0; s < lease_slot_; ++s) {
            if (client_lease_alive(mtx_.block()->leases[s], now_ns)) return false;
        }
        return lease_slot_ >= 0;
    }

    void read_rx_cursorless(long idx, long B, long C, int64_t now_ns) {
        const uint64_t w = h_->rx.write_pos.load(std::memory_order_acquire);
        const uint32_t epid = h_->engine_pid.load(std::memory_order_relaxed);
        const uint32_t hw_p = h_->engine_hw_period_frames.load(std::memory_order_relaxed);
        const bool simple_air = (h_->telem_flags.load(std::memory_order_relaxed) & CL_TELEM_SIMPLE_AIR) != 0u;
        const bool is_primary = primary_lease_is_me(now_ns);
        const uint32_t ring_mask = h_->rx.frames - 1u;

        if (!simple_air && is_primary) {
            /* L0 Bit-Exact Duplex mode: consume immediately during 300 ms prewarm so RingServo converges before first ramp sample */
            rx_seq_init_ = false;
            const uint32_t got_u = ring_read(h_, h_->rx, static_cast<uint32_t>(C), static_cast<uint32_t>(B), [&](uint32_t c) -> int32_t * {
                return in_map_[c] != nullptr ? in_map_[c]->b[idx] : nullptr;
            });
            (void)got_u;
            for (long c = 0; c < C; ++c) {
                if (in_map_[c] == nullptr) continue;
                int32_t *dst = in_map_[c]->b[idx];
                for (long i = 0; i < B; ++i) dst[i] = static_cast<int32_t>(static_cast<uint32_t>(dst[i]) << 8);
            }
            return;
        }

        const uint64_t cushion = simple_air
            ? target_rx_cushion_frames(B, hw_p)
            : (static_cast<uint64_t>(B) + 144ULL);

        if (!rx_seq_init_ || (epid != 0u && epid != seen_engine_pid_)) {
            const uint64_t rd0 = h_->rx.read_pos.load(std::memory_order_acquire);
            const uint64_t init_avail = (w >= rd0) ? (w - rd0) : 0ULL;
            if (w == 0ULL || (is_primary && init_avail < static_cast<uint64_t>(B))) {
                for (long c = 0; c < C; ++c) {
                    if (in_map_[c] != nullptr) std::memset(in_map_[c]->b[idx], 0, static_cast<size_t>(B) * sizeof(int32_t));
                }
                if (is_primary) {
                    seen_engine_pid_ = epid;
                    h_->rx.read_pos.store(w, std::memory_order_release);
                    h_->rx.underruns.fetch_add(1u, std::memory_order_relaxed);
                }
                return;
            }
            seen_engine_pid_ = epid;
            rx_seq_init_ = true;
            if (is_primary && init_avail <= cushion + 2ULL * static_cast<uint64_t>(B)) {
                /* Lossless sample-0 attach for primary client right after engine prime */
                local_rx_seq_ = rd0;
                xfade_pos_ = kXfadeSamples;
            } else {
                local_rx_seq_ = (w >= cushion) ? (w - cushion) : 0ULL;
                xfade_old_seq_ = local_rx_seq_;
                xfade_pos_ = 0; /* Smooth 5 ms fade-in from silence for secondary client attaching mid-stream */
                std::memset(last_rx_sample_, 0, sizeof(last_rx_sample_));
            }
        }

        const uint64_t avail = (w >= local_rx_seq_) ? (w - local_rx_seq_) : 0ULL;
        const uint64_t max_keep = std::min<uint64_t>(static_cast<uint64_t>(h_->rx.frames) - 256ULL,
                                                     cushion + 3ULL * static_cast<uint64_t>(B) + 1024ULL);
        bool use_old_ring_in_xfade = false;
        if (avail < static_cast<uint64_t>(B) || avail > max_keep || w < local_rx_seq_) {
            if (is_primary && avail < static_cast<uint64_t>(B)) {
                h_->rx.underruns.fetch_add(1u, std::memory_order_relaxed);
            }
            if (!simple_air && is_primary && avail < static_cast<uint64_t>(B)) {
                /* In L0 Bypass mode (!simple_air), let sink_prepare_slot re-prime cleanly on underrun */
                rx_seq_init_ = false;
                align_pulsed_ = true;
                h_->rx.read_pos.store(w, std::memory_order_release);
                for (long c = 0; c < C; ++c) {
                    if (in_map_[c] != nullptr) std::memset(in_map_[c]->b[idx], 0, static_cast<size_t>(B) * sizeof(int32_t));
                }
                return;
            }
            /* Self-healing recenter to cushion midpoint with 5 ms (240-sample) cosine crossfade! */
            xfade_old_seq_ = local_rx_seq_;
            use_old_ring_in_xfade = (w >= xfade_old_seq_) && ((w - xfade_old_seq_) + static_cast<uint64_t>(kXfadeSamples) <= h_->rx.frames) && (avail >= static_cast<uint64_t>(B));
            local_rx_seq_ = (w >= cushion) ? (w - cushion) : ((w >= static_cast<uint64_t>(B)) ? (w - static_cast<uint64_t>(B)) : w);
            xfade_pos_ = 0;
            xfade_from_ring_ = use_old_ring_in_xfade;
        }

        const uint64_t got_avail = (w >= local_rx_seq_) ? (w - local_rx_seq_) : 0ULL;
        const long got = static_cast<long>(std::min<uint64_t>(got_avail, static_cast<uint64_t>(B)));

        const bool mask_ready = mtx_.is_open() && (mtx_.block()->rx_mask_ready.load(std::memory_order_acquire) != 0u);
        uint64_t rx_ch_mask[4] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL };
        if (mask_ready) {
            for (int g = 0; g < 4; ++g) rx_ch_mask[g] = h_->channel_mask[g].load(std::memory_order_relaxed);
        }
        const auto &ftbl = cos_xfade_q15();
        const long xf_start = xfade_pos_;

        for (long c = 0; c < C; ++c) {
            if (in_map_[c] == nullptr) continue;
            int32_t *dst = in_map_[c]->b[idx];
            const bool lane_active = ((rx_ch_mask[c >> 6] >> (c & 63)) & 1ULL) != 0ULL;
            if (!lane_active && xf_start >= kXfadeSamples) {
                std::memset(dst, 0, static_cast<size_t>(B) * sizeof(int32_t));
                last_rx_sample_[c] = 0;
                continue;
            }
            const int32_t *lane = cl_shm_lane(h_, &h_->rx, static_cast<uint32_t>(c));
            long xf_cur = xf_start;
            for (long i = 0; i < got; ++i) {
                int32_t v_new = static_cast<int32_t>(static_cast<uint32_t>(lane[(local_rx_seq_ + static_cast<uint64_t>(i)) & ring_mask]) << 8);
                if (xf_cur < kXfadeSamples) {
                    const int32_t w_new = ftbl[static_cast<size_t>(xf_cur)];
                    const int32_t v_old = xfade_from_ring_
                        ? static_cast<int32_t>(static_cast<uint32_t>(lane[(xfade_old_seq_ + static_cast<uint64_t>(i)) & ring_mask]) << 8)
                        : last_rx_sample_[c];
                    const int64_t blended = (static_cast<int64_t>(v_old >> 8) * (32768 - w_new) +
                                             static_cast<int64_t>(v_new >> 8) * w_new) >> 15;
                    v_new = static_cast<int32_t>(static_cast<uint32_t>(std::clamp<int64_t>(blended, -8388608, 8388607)) << 8);
                    ++xf_cur;
                }
                dst[i] = v_new;
            }
            for (long i = got; i < B; ++i) dst[i] = 0;
            last_rx_sample_[c] = (got > 0) ? dst[got - 1] : 0;
        }
        if (xfade_pos_ < kXfadeSamples) {
            xfade_pos_ = std::min<long>(kXfadeSamples, xfade_pos_ + got);
        }
        local_rx_seq_ += static_cast<uint64_t>(got);

        /* Only the primary leased client publishes rx.read_pos watermark for CrossLinkEngine's RingServo —
           secondary simultaneous ASIO clients NEVER touch rx.read_pos so zero samples are ever stolen! */
        if (is_primary) {
            h_->rx.read_pos.store(local_rx_seq_, std::memory_order_release);
        }
    }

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
        double due_ns_f = static_cast<double>(qpc_ns());
        double trim_ppm_lp = 0.0;
        long idx = 0;
        ASIOTime tinfo{};
        while (!stop_.load(std::memory_order_acquire)) {
            const int64_t due = static_cast<int64_t>(std::llround(due_ns_f));
            wait_until_ns(timer, due);
            const int64_t now = qpc_ns();
            if (now - due > 50000000LL) {
                due_ns_f = static_cast<double>(now);
            }
            bool engine = false;
            const bool is_primary = primary_lease_is_me(now);
            if (lease_slot_ >= 0 && lease_slot_ < static_cast<int>(CL_MULTI_TX_LEASES) && mtx_.is_open()) {
                ClShmClientLease &L = mtx_.block()->leases[lease_slot_];
                L.io_frames.store(static_cast<uint32_t>(B), std::memory_order_relaxed);
                L.channels.store(static_cast<uint32_t>(C), std::memory_order_relaxed);
                L.heartbeat_ns.store(now, std::memory_order_release);
            }
            double target_trim_ppm = 0.0;
            if (h_ != nullptr) {
                h_->driver_heartbeat.fetch_add(1u, std::memory_order_relaxed);
                h_->driver_heartbeat_ns.store(now, std::memory_order_release);
                if (is_primary) {
                    h_->driver_io_cycles.fetch_add(1u, std::memory_order_relaxed);
                    h_->driver_io_frames.store(static_cast<uint32_t>(B), std::memory_order_relaxed);
                }
                engine = engine_alive(*h_, now);
                if (engine && (h_->telem_flags.load(std::memory_order_relaxed) & CL_TELEM_SIMPLE_AIR) != 0u) {
                    const int32_t q16 = h_->clock_trim_ppm_q16.load(std::memory_order_relaxed);
                    target_trim_ppm = std::clamp(static_cast<double>(q16) / 65536.0, -kMaxClockTrimPpm, kMaxClockTrimPpm);
                }
                trim_ppm_lp += 0.12 * (target_trim_ppm - trim_ppm_lp);
                if (!engine && std::fabs(trim_ppm_lp) < 1e-4) trim_ppm_lp = 0.0;
                const double ns_per_frame = 1e9 / (static_cast<double>(rate) * (1.0 + trim_ppm_lp * 1e-6));
                if (is_primary) {
                    clock_publish(h_->clock, pos_, due, static_cast<int64_t>(std::llround(4294967296.0 * ns_per_frame)));
                }
                /* Autonomous Clock Invariant: NEVER fire kAsioResetRequest into VB-Audio Matrix / Fairlight Live
                   when CrossLinkEngine restarts or pauses! Keep ticking smoothly until engine returns. */
            }
            if (engine && h_ != nullptr) {
                read_rx_cursorless(idx, B, C, now);
            } else {
                rx_seq_init_ = false;
                align_pulsed_ = false;
                for (long c = 0; c < C; ++c)
                    if (in_map_[c] != nullptr) std::memset(in_map_[c]->b[idx], 0, static_cast<size_t>(B) * sizeof(int32_t));
                if (h_ != nullptr && is_primary) {
                    h_->rx.read_pos.store(h_->rx.write_pos.load(std::memory_order_acquire), std::memory_order_release);
                }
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
            if (engine && h_ != nullptr && (lease_slot_ == 0 || (lease_slot_ == 1 && mtx_.is_open()) || (lease_slot_ < 0 && !mtx_.is_open()))) {
                uint64_t tx_mask[4] = {};
                for (long c = 0; c < C; ++c) {
                    if (out_map_[c] != nullptr) {
                        const int32_t *p = out_map_[c]->b[idx];
                        int32_t *d = scratch_.data() + static_cast<size_t>(c) * static_cast<size_t>(B);
                        int32_t or_acc = 0;
                        for (long i = 0; i < B; ++i) {
                            const int32_t v = p[i];
                            or_acc |= v;
                            d[i] = std::clamp<int32_t>(v >> 8, -8388608, 8388607);
                        }
                        if (or_acc != 0) tx_mask[c >> 6] |= (1ULL << (c & 63));
                    }
                }
                if (lease_slot_ >= 0 && lease_slot_ < static_cast<int>(CL_MULTI_TX_LEASES) && mtx_.is_open()) {
                    ClShmClientLease &L = mtx_.block()->leases[lease_slot_];
                    for (uint32_t g = 0u; g < 4u; ++g) L.active_tx_mask[g].store(tx_mask[g], std::memory_order_relaxed);
                    L.mask_valid.store(1u, std::memory_order_release);
                }
                auto tx_src = [&](uint32_t c) -> const int32_t * {
                    if (((tx_mask[c >> 6u] >> (c & 63u)) & 1ULL) == 0ULL) return nullptr;
                    return scratch_.data() + static_cast<size_t>(c) * static_cast<size_t>(B);
                };
                if (lease_slot_ == 1 && mtx_.is_open()) {
                    ring_write(mtx_.block(), mtx_.block()->sub1_ring, static_cast<uint32_t>(C), static_cast<uint32_t>(B), tx_src);
                } else {
                    ring_write(h_, h_->tx, static_cast<uint32_t>(C), static_cast<uint32_t>(B), tx_src);
                }
            }
            pos_ += static_cast<uint64_t>(B);
            const double period_ns = (static_cast<double>(B) * 1e9) / (static_cast<double>(rate) * (1.0 + trim_ppm_lp * 1e-6));
            due_ns_f += period_ns;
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
    MultiTxMapping mtx_;
    TapMapping tap_;
    ClShmHeader *h_ = nullptr;
    int lease_slot_ = -1;
    uint64_t inst_id_ = 0u;
    uint64_t local_rx_seq_ = 0u;
    uint64_t xfade_old_seq_ = 0u;
    long xfade_pos_ = kXfadeSamples;
    bool xfade_from_ring_ = false;
    bool rx_seq_init_ = false;
    bool align_pulsed_ = false;
    uint32_t seen_engine_pid_ = 0u;
    int32_t last_rx_sample_[kMaxChannels] = {};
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
