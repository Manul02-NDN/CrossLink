#include "cl_audio_io.hpp"

#include "ulac_hal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace crosslink {

struct AudioIo::Impl {
    std::unique_ptr<ulac::hal::IAudioHal> hal;
#if defined(_WIN32)
    std::unique_ptr<WasapiLoopback> loop;
#endif
};

AudioIo::AudioIo() : impl_(std::make_unique<Impl>()) {}
AudioIo::~AudioIo() { close(); }

static uint32_t pow2_at_least(uint32_t v) {
    uint32_t p = 1u;
    while (p < v) p <<= 1u;
    return p;
}

bool AudioIo::open(const AudioIoConfig &c, std::string &err) {
    close();
    cfg_ = c;
    const uint32_t frames = pow2_at_least(c.sample_rate / 10u); /* 100 ms of slack */
    in_.init(c.channels, frames);
    out_.init(c.channels, frames);
    playback_armed_.store(!c.output || !c.defer_output_dma, std::memory_order_release);

    if (c.loopback) {
#if defined(_WIN32)
        impl_->loop = std::make_unique<WasapiLoopback>();
        if (!impl_->loop->start(in_, c.channels, c.sample_rate, err)) { impl_->loop.reset(); return false; }
        std::snprintf(desc_cache_, sizeof(desc_cache_), "WASAPI loopback (default render endpoint)");
        open_ = true;
        return true;
#else
        err = "loopback capture is a Windows (WASAPI) source; on macOS select the CrossLink System (2 ch) device as the output";
        return false;
#endif
    }
    impl_->hal = ulac::hal::create_platform_hal();
    if (!impl_->hal) { err = "no audio HAL on this platform"; return false; }
    ulac::hal::HalConfig h{};
    h.sample_rate_hz = c.sample_rate;
    h.channels = c.channels;
    h.input_channels = c.input ? c.channels : 0u;
    h.output_channels = c.output ? c.channels : 0u;
    h.frames_per_callback = c.frames_per_callback;
    h.enable_input = c.input;
    h.enable_output = c.output;
    h.prefer_exclusive = c.backend == "wasapi-exclusive" || c.backend == "asio";
    h.silent_output = false;
    /* Defer hardware DMA start when output-only so WASAPI Exclusive never spins dry during the 300 ms RX warm-up */
    h.defer_dma_start = c.output && !c.input && c.defer_output_dma;
    h.backend = c.backend;
    h.device = c.device;
    const uint16_t ch = c.channels;
    LocalRing *in = &in_, *out = &out_;
    std::atomic<bool> *armed = &playback_armed_;
    std::atomic<uint16_t> *act_in_ptr = &actual_in_ch_;
    actual_in_ch_.store(ch, std::memory_order_release);
    const bool want_in = c.input, want_out = c.output;
    const bool ok = impl_->hal->open(h, [in, out, armed, act_in_ptr, ch, want_in, want_out](const int32_t *ip, int32_t *op, uint32_t cb_frames, int64_t) {
        if (want_in && ip != nullptr) {
            const uint32_t valid_in = act_in_ptr->load(std::memory_order_acquire);
            ring_write(in->base(), in->ring(), ch, cb_frames, [ip, cb_frames, valid_in](uint32_t k) -> const int32_t * {
                return (k < valid_in) ? (ip + static_cast<size_t>(k) * cb_frames) : nullptr;
            });
        }
        if (want_out && op != nullptr) {
            if (!armed->load(std::memory_order_acquire)) {
                std::memset(op, 0, static_cast<size_t>(ch) * cb_frames * sizeof(int32_t));
            } else {
                (void)ring_read(out->base(), out->ring(), ch, cb_frames, [op, cb_frames](uint32_t k) { return op + static_cast<size_t>(k) * cb_frames; });
            }
        }
    });
    if (!ok) { err = "the audio device did not open (" + (c.device.empty() ? std::string("system default") : c.device) + ")"; impl_->hal.reset(); return false; }
    {
        const auto t0 = impl_->hal->telemetry();
        if (want_in && t0.actual_input_channels > 0u) {
            actual_in_ch_.store(static_cast<uint16_t>(std::min<uint32_t>(t0.actual_input_channels, ch)), std::memory_order_release);
        }
    }
    if (!impl_->hal->start()) { err = "the audio device did not start"; impl_->hal->close(); impl_->hal.reset(); return false; }
    {
        const auto t = impl_->hal->telemetry();
        std::snprintf(desc_cache_, sizeof(desc_cache_), "%s %s %u Hz burst %u",
                      t.backend_name.c_str(), t.sharing_mode.c_str(), t.actual_sample_rate, t.frames_per_burst);
    }
    open_ = true;
    return true;
}

bool AudioIo::arm_playback() {
    playback_armed_.store(true, std::memory_order_release);
    if (impl_->hal) impl_->hal->trigger_armed_start();
    return true;
}

uint32_t AudioIo::burst_frames() const {
    if (impl_->hal) {
        const uint32_t b = impl_->hal->telemetry().frames_per_burst;
        if (b > 0u) return b;
    }
    return cfg_.frames_per_callback > 0u ? cfg_.frames_per_callback : 480u;
}

void AudioIo::close() {
    playback_armed_.store(false, std::memory_order_release);
    if (impl_->hal) { impl_->hal->stop(); impl_->hal->close(); impl_->hal.reset(); }
#if defined(_WIN32)
    if (impl_->loop) { impl_->loop->stop(); impl_->loop.reset(); }
#endif
    open_ = false;
    std::snprintf(desc_cache_, sizeof(desc_cache_), "closed");
}

double AudioIo::device_clock_ppm() const {
    if (impl_->hal) return impl_->hal->telemetry().device_clock_ppm;
#if defined(_WIN32)
    if (impl_->loop) return impl_->loop->clock_ppm();
#endif
    return 0.0;
}

uint64_t AudioIo::xruns() const {
    uint64_t x = in_.xruns() + out_.xruns();
    if (impl_->hal) x += impl_->hal->telemetry().xrun_count;
    return x;
}

uint64_t AudioIo::device_xruns() const { return impl_->hal ? impl_->hal->telemetry().xrun_count : 0u; }

std::string AudioIo::describe() const {
    if (impl_->hal) {
        const auto t = impl_->hal->telemetry();
        char b[160];
        std::snprintf(b, sizeof(b), "%s %s %u Hz burst %u", t.backend_name.c_str(), t.sharing_mode.c_str(), t.actual_sample_rate, t.frames_per_burst);
        return b;
    }
#if defined(_WIN32)
    if (impl_->loop) return "WASAPI loopback (default render endpoint)";
#endif
    return "closed";
}

std::vector<std::string> AudioIo::list_devices() {
    std::vector<std::string> v;
    v.emplace_back("System default");
#if defined(_WIN32)
    const std::string inv = ulac::hal::win32_audio_inventory();
    size_t a = 0u;
    while (a < inv.size()) {
        size_t b = inv.find('\n', a);
        if (b == std::string::npos) b = inv.size();
        std::string line = inv.substr(a, b - a);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) v.push_back(line);
        a = b + 1u;
    }
#endif
    return v;
}

std::vector<PhysicalOutputOption> AudioIo::list_physical_outputs() {
    std::vector<PhysicalOutputOption> out;
#if defined(_WIN32)
    const std::string inv = ulac::hal::win32_audio_inventory();
    std::string def_render_name;
    std::vector<std::pair<std::string, bool>> renders;
    std::vector<std::string> asios;

    size_t a = 0u;
    while (a < inv.size()) {
        size_t b = inv.find('\n', a);
        if (b == std::string::npos) b = inv.size();
        std::string line = inv.substr(a, b - a);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        a = b + 1u;
        if (line.rfind("RENDER  ", 0) == 0) {
            const bool is_def = (line.find("[DEFAULT]") != std::string::npos);
            std::string nm = line.substr(8);
            const size_t bar = nm.find(" | ");
            if (bar != std::string::npos) nm = nm.substr(0, bar);
            else if (is_def) {
                const size_t df = nm.find(" [DEFAULT]");
                if (df != std::string::npos) nm = nm.substr(0, df);
            }
            if (!nm.empty() && nm.find("CrossLink") == std::string::npos) {
                renders.emplace_back(nm, is_def);
                if (is_def && def_render_name.empty()) def_render_name = nm;
            }
        } else if (line.rfind("ASIO    ", 0) == 0) {
            std::string nm = line.substr(8);
            if (!nm.empty() && nm.find("CrossLink") == std::string::npos) {
                asios.push_back(nm);
            }
        }
    }

    const std::string def_lbl = def_render_name.empty()
        ? "Системний вихід за замовчуванням (WASAPI Shared)"
        : ("За замовч.: " + def_render_name + " (WASAPI Shared)");
    out.push_back(PhysicalOutputOption{ def_lbl, "wasapi-shared", "", true });

    for (const auto &r : renders) {
        out.push_back(PhysicalOutputOption{
            std::string(r.second ? "★ " : "") + r.first + " (WASAPI Shared)",
            "wasapi-shared", r.first, r.second
        });
        out.push_back(PhysicalOutputOption{
            r.first + " (WASAPI Exclusive)",
            "wasapi-exclusive", r.first, false
        });
    }
    for (const auto &d : asios) {
        out.push_back(PhysicalOutputOption{
            d + " (ASIO)",
            "asio", d, false
        });
    }
#elif defined(__APPLE__)
    out.push_back(PhysicalOutputOption{ "Системний вихід macOS (CoreAudio)", "", "", true });
#else
    out.push_back(PhysicalOutputOption{ "Системний аудіовихід ОС", "", "", true });
#endif
    return out;
}

} /* namespace crosslink */
