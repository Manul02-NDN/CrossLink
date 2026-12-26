/*
 * WASAPI loopback capture of the default render endpoint (what Windows plays) into a planar 24-bit-in-int32 ring.
 *   - shared mode, AUDCLNT_STREAMFLAGS_LOOPBACK | EVENTCALLBACK (Windows 10+), mix format (float32 or PCM);
 *   - capture thread registered with MMCSS "Pro Audio"; no allocation in the capture loop (scratch sized at start);
 *   - feed-forward clock: IAudioClock::GetPosition(position, qpc) -> device clock vs QueryPerformanceCounter, ppm
 *     over a sliding 10 s window (the engine's ClockServo uses it to steer the TX frame clock);
 *   - endpoint silence (AUDCLNT_BUFFERFLAGS_SILENT, or no packets because nothing plays) keeps the ring advancing
 *     with zeros on the QPC clock so the stream never stalls.
 * The mix sample rate must equal the stream rate (48 / 96 kHz): no resampling in the capture path.
 * Own code on the Windows SDK (mmdeviceapi.h, audioclient.h, avrt.h).
 */
#if defined(_WIN32)

#include "cl_audio_io.hpp"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace crosslink {

namespace {
template <class T> void safe_release(T *&p) {
    if (p != nullptr) { p->Release(); p = nullptr; }
}
int64_t qpc_ns() {
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<int64_t>(static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(freq));
}
constexpr int32_t kMax24 = 8388607, kMin24 = -8388608;
}

struct WasapiLoopback::Impl {
    std::thread th;
    std::atomic<bool> stop{ false };
    std::atomic<double> ppm{ 0.0 };
    std::atomic<uint64_t> packets{ 0u };
    std::atomic<int> started{ 0 }; /* 0 pending, 1 ok, -1 failed */
    std::string err;
    LocalRing *ring = nullptr;
    uint16_t channels = 2u;
    uint32_t rate = 48000u;

    void run() {
        const HRESULT hc = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *en = nullptr;
        IMMDevice *dev = nullptr;
        IAudioClient *ac = nullptr;
        IAudioCaptureClient *cc = nullptr;
        IAudioClock *clk = nullptr;
        WAVEFORMATEX *wf = nullptr;
        HANDLE ev = nullptr, mm = nullptr;
        auto fail = [&](const char *what, HRESULT hr) {
            char b[160];
            std::snprintf(b, sizeof(b), "WASAPI loopback: %s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
            err = b;
            started.store(-1);
        };
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&en));
        if (FAILED(hr)) { fail("MMDeviceEnumerator", hr); goto done; }
        hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (FAILED(hr)) { fail("GetDefaultAudioEndpoint(render)", hr); goto done; }
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&ac));
        if (FAILED(hr)) { fail("Activate(IAudioClient)", hr); goto done; }
        hr = ac->GetMixFormat(&wf);
        if (FAILED(hr)) { fail("GetMixFormat", hr); goto done; }
        if (wf->nSamplesPerSec != rate) {
            char b[200];
            std::snprintf(b, sizeof(b), "WASAPI loopback: the default output runs at %lu Hz, the stream at %u Hz (set the Windows output format to %u Hz)",
                          static_cast<unsigned long>(wf->nSamplesPerSec), rate, rate);
            err = b;
            started.store(-1);
            goto done;
        }
        {
            bool is_float = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
            if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                const auto *x = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
                is_float = IsEqualGUID(x->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
            }
            const uint32_t bits = wf->wBitsPerSample;
            const uint32_t dev_ch = wf->nChannels;
            if (!is_float && bits != 16u && bits != 24u && bits != 32u) { fail("mix format (bits)", E_FAIL); goto done; }

            ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const REFERENCE_TIME dur = 200000; /* 20 ms buffer */
            hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, dur, 0, wf, nullptr);
            if (FAILED(hr)) { fail("IAudioClient::Initialize(loopback)", hr); goto done; }
            hr = ac->SetEventHandle(ev);
            if (FAILED(hr)) { fail("SetEventHandle", hr); goto done; }
            hr = ac->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&cc));
            if (FAILED(hr)) { fail("GetService(IAudioCaptureClient)", hr); goto done; }
            hr = ac->GetService(__uuidof(IAudioClock), reinterpret_cast<void **>(&clk));
            if (FAILED(hr)) clk = nullptr;
            UINT64 clk_freq = 0u;
            if (clk != nullptr) clk->GetFrequency(&clk_freq);

            DWORD task = 0;
            mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
            /* scratch: planar, max 1 s */
            const uint32_t maxf = rate;
            std::vector<int32_t> planar(static_cast<size_t>(channels) * maxf, 0);
            std::vector<int32_t> zeros(static_cast<size_t>(channels) * 480u, 0);
            hr = ac->Start();
            if (FAILED(hr)) { fail("IAudioClient::Start", hr); goto done; }
            started.store(1);

            /* clock window */
            UINT64 p0 = 0u, q0 = 0u;
            bool have0 = false;
            int64_t written_ns_anchor = qpc_ns();
            uint64_t written = 0u; /* frames written to the ring (real + silence fill) */
            int64_t last_pkt_ns = written_ns_anchor;
            while (!stop.load(std::memory_order_acquire)) {
                const DWORD w = WaitForSingleObject(ev, 10);
                bool got = false;
                UINT32 n = 0u;
                while (SUCCEEDED(cc->GetNextPacketSize(&n)) && n > 0u) {
                    BYTE *data = nullptr;
                    UINT32 frames = 0u;
                    DWORD flags = 0u;
                    if (FAILED(cc->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                    const uint32_t fr = std::min<uint32_t>(frames, maxf);
                    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u || data == nullptr;
                    for (uint32_t c = 0u; c < channels; ++c) {
                        int32_t *dst = planar.data() + static_cast<size_t>(c) * fr;
                        if (silent || c >= dev_ch) { std::memset(dst, 0, fr * sizeof(int32_t)); continue; }
                        for (uint32_t i = 0u; i < fr; ++i) {
                            const size_t idx = static_cast<size_t>(i) * dev_ch + c;
                            int32_t v = 0;
                            if (is_float && bits == 32u) {
                                const float s = reinterpret_cast<const float *>(data)[idx];
                                if (!std::isfinite(s)) {
                                    v = 0;
                                } else {
                                    const float sc = std::clamp(s, -1.0f, 1.0f) * 8388608.0f;
                                    v = sc >= 8388607.0f ? kMax24 : (sc <= -8388608.0f ? kMin24 : static_cast<int32_t>(std::lrintf(sc)));
                                }
                            } else if (bits == 16u) {
                                v = static_cast<int32_t>(reinterpret_cast<const int16_t *>(data)[idx]) * 256;
                            } else if (bits == 24u) {
                                const uint8_t *p = data + idx * 3u;
                                v = static_cast<int32_t>(static_cast<uint32_t>(p[0]) << 8 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 24) >> 8;
                            } else {
                                v = reinterpret_cast<const int32_t *>(data)[idx] >> 8;
                            }
                            dst[i] = v;
                        }
                    }
                    cc->ReleaseBuffer(frames);
                    ring_write(ring->base(), ring->ring(), channels, fr, [&](uint32_t k) -> const int32_t * { return planar.data() + static_cast<size_t>(k) * fr; });
                    written += fr;
                    packets.fetch_add(1u, std::memory_order_relaxed);
                    got = true;
                }
                const int64_t now = qpc_ns();
                if (got) last_pkt_ns = now;
                if (!got && w == WAIT_TIMEOUT && now - last_pkt_ns > 40000000LL) {
                    /* nothing plays: the loopback endpoint delivers no packets; keep the stream advancing with zeros on
                       the QPC clock (whole 1 ms frames). Only after 40 ms without a packet: the device period (~10 ms)
                       equals the wait timeout, so a timeout alone does not mean silence (filling then would count the
                       same time twice and overrun the ring). The catch-up covers the whole hole since the last packet. */
                    const uint64_t due = static_cast<uint64_t>((now - written_ns_anchor) / 1000000LL) * (rate / 1000u);
                    while (written + rate / 1000u <= due) {
                        const uint32_t fr = rate / 1000u;
                        ring_write(ring->base(), ring->ring(), channels, fr, [&](uint32_t k) -> const int32_t * { return zeros.data() + static_cast<size_t>(k) * fr; });
                        written += fr;
                    }
                } else if (got) {
                    /* re-anchor the silence clock to real audio */
                    written_ns_anchor = now - static_cast<int64_t>(written * 1000000000ULL / rate);
                }
                /* device clock vs QPC */
                if (clk != nullptr && clk_freq > 0u) {
                    UINT64 pos = 0u, qpc = 0u; /* qpc in 100 ns units */
                    if (SUCCEEDED(clk->GetPosition(&pos, &qpc)) && qpc > 0u) {
                        if (!have0) { p0 = pos; q0 = qpc; have0 = true; }
                        const double dq = static_cast<double>(qpc - q0) * 1e-7;
                        if (dq >= 2.0) {
                            const double dp = static_cast<double>(pos - p0) / static_cast<double>(clk_freq);
                            if (dp > 0.0) ppm.store((dp / dq - 1.0) * 1e6, std::memory_order_relaxed);
                            if (dq >= 10.0) { p0 = pos; q0 = qpc; } /* sliding 10 s window */
                        }
                    }
                }
            }
            ac->Stop();
        }
    done:
        if (started.load() == 0) started.store(-1);
        if (mm != nullptr) AvRevertMmThreadCharacteristics(mm);
        if (ev != nullptr) CloseHandle(ev);
        if (wf != nullptr) CoTaskMemFree(wf);
        safe_release(clk);
        safe_release(cc);
        safe_release(ac);
        safe_release(dev);
        safe_release(en);
        if (SUCCEEDED(hc)) CoUninitialize();
    }
};

WasapiLoopback::WasapiLoopback() : impl_(std::make_unique<Impl>()) {}
WasapiLoopback::~WasapiLoopback() { stop(); }

bool WasapiLoopback::start(LocalRing &ring, uint16_t channels, uint32_t sample_rate, std::string &err) {
    stop();
    impl_->ring = &ring;
    impl_->channels = channels;
    impl_->rate = sample_rate;
    impl_->stop.store(false);
    impl_->started.store(0);
    impl_->th = std::thread([this] { impl_->run(); });
    for (int i = 0; i < 300 && impl_->started.load() == 0; ++i) Sleep(10);
    if (impl_->started.load() != 1) {
        err = impl_->err.empty() ? std::string("WASAPI loopback did not start") : impl_->err;
        stop();
        return false;
    }
    return true;
}

void WasapiLoopback::stop() {
    impl_->stop.store(true);
    if (impl_->th.joinable()) impl_->th.join();
}

double WasapiLoopback::clock_ppm() const { return impl_->ppm.load(std::memory_order_relaxed); }
uint64_t WasapiLoopback::packets() const { return impl_->packets.load(std::memory_order_relaxed); }

} /* namespace crosslink */
#endif
