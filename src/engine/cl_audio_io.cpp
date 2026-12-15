#include "cl_audio_io.hpp"

#include "ulac_hal.hpp"

#include <algorithm>
#include <cstdio>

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
    if (c.loopback) {
#if defined(_WIN32)
        impl_->loop = std::make_unique<WasapiLoopback>();
        if (!impl_->loop->start(in_, c.channels, c.sample_rate, err)) { impl_->loop.reset(); return false; }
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
    h.frames_per_callback = c.frames_per_callback;
    h.enable_input = c.input;
    h.enable_output = c.output;
    h.prefer_exclusive = c.backend == "wasapi-exclusive" || c.backend == "asio";
    h.silent_output = false;
    h.backend = c.backend;
    h.device = c.device;
    const uint16_t ch = c.channels;
    LocalRing *in = &in_, *out = &out_;
    const bool want_in = c.input, want_out = c.output;
    const bool ok = impl_->hal->open(h, [in, out, ch, want_in, want_out](const int32_t *ip, int32_t *op, uint32_t frames, int64_t) {
        if (want_in && ip != nullptr)
            ring_write(in->base(), in->ring(), ch, frames, [ip, frames](uint32_t k) { return ip + static_cast<size_t>(k) * frames; });
        if (want_out && op != nullptr)
            (void)ring_read(out->base(), out->ring(), ch, frames, [op, frames](uint32_t k) { return op + static_cast<size_t>(k) * frames; });
    });
    if (!ok) { err = "the audio device did not open (" + (c.device.empty() ? std::string("system default") : c.device) + ")"; impl_->hal.reset(); return false; }
    if (!impl_->hal->start()) { err = "the audio device did not start"; impl_->hal->close(); impl_->hal.reset(); return false; }
    open_ = true;
    return true;
}

void AudioIo::close() {
    if (impl_->hal) { impl_->hal->stop(); impl_->hal->close(); impl_->hal.reset(); }
#if defined(_WIN32)
    if (impl_->loop) { impl_->loop->stop(); impl_->loop.reset(); }
#endif
    open_ = false;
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

} /* namespace crosslink */
