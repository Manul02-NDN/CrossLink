/*
 * Audio I/O of CrossLinkEngine:
 *   - physical OS devices through the libulac256 v1.9.0-unified platform HAL (macOS CoreAudio HALOutput; Windows
 *     WASAPI shared / exclusive with double-buffer pre-fill & deferred DMA start, or clean-room full-duplex ASIO);
 *   - Windows WASAPI loopback capture of the default render endpoint (cl_wasapi_loopback.cpp);
 *   - the CrossLink SHM Ring of the virtual driver.
 * Device callbacks exchange audio with the engine threads through lock-free planar rings (LocalRing).
 */
#ifndef CROSSLINK_AUDIO_IO_HPP
#define CROSSLINK_AUDIO_IO_HPP

#include "crosslink/cl_shm_map.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace crosslink {

/* Heap planar SPSC ring with the SHM ring semantics (cl_virtual_shm.h) */
class LocalRing {
public:
    void init(uint32_t channels, uint32_t frames_pow2) {
        r_ = std::make_unique<ClShmRing>();
        r_->channels = channels;
        r_->frames = frames_pow2;
        r_->lane_offset = 0u;
        r_->write_pos.store(0u);
        r_->read_pos.store(0u);
        r_->underruns.store(0u);
        r_->overruns.store(0u);
        buf_.assign(static_cast<size_t>(channels) * frames_pow2, 0);
    }
    bool       ready() const { return r_ != nullptr; }
    ClShmRing &ring() { return *r_; }
    void      *base() { return buf_.data(); }
    uint64_t   available() const { return r_ ? ring_available(*r_) : 0u; }
    uint64_t   xruns() const { return r_ ? r_->underruns.load() + r_->overruns.load() : 0u; }

private:
    std::unique_ptr<ClShmRing> r_;
    std::vector<int32_t>       buf_;
};

struct AudioIoConfig {
    uint32_t    sample_rate = 48000u;
    uint16_t    channels = 2u;
    uint16_t    frames_per_callback = 48u;
    bool        input = false;
    bool        output = false;
    bool        loopback = false;       /* Windows: capture what the default render endpoint plays */
    bool        defer_output_dma = true;/* Gate render DMA / ring_read until arm_playback() pre-fills LocalRing (0 startup XRUNs) */
    std::string backend;                /* Windows: "", "asio", "wasapi-shared", "wasapi-exclusive" */
    std::string device;
};

struct PhysicalOutputOption {
    std::string label;
    std::string backend;
    std::string device;
    bool        is_default = false;
};

class AudioIo {
public:
    AudioIo();
    ~AudioIo();
    bool open(const AudioIoConfig &c, std::string &err);
    void close();
    bool is_open() const { return open_; }

    /* Arms output LocalRing consumption and triggers deferred WASAPI Exclusive / ASIO DMA start after pre-fill */
    bool     arm_playback();
    bool     is_playback_armed() const { return playback_armed_.load(std::memory_order_acquire); }
    uint32_t burst_frames() const;

    LocalRing &capture() { return in_; }   /* device -> engine */
    LocalRing &playback() { return out_; } /* engine -> device */
    uint16_t   channels() const { return cfg_.channels; }
    double     device_clock_ppm() const;
    uint64_t   xruns() const;
    uint64_t   device_xruns() const; /* device-level glitches only (the rings are counted by their TX / RX users) */
    std::string describe() const;
    const char *describe_cstr() const noexcept { return desc_cache_; }

    /* listing for the UI (best effort, no side effects) */
    static std::vector<std::string> list_devices();
    static std::vector<PhysicalOutputOption> list_physical_outputs();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    AudioIoConfig cfg_;
    LocalRing in_, out_;
    std::atomic<uint16_t> actual_in_ch_{0u};
    std::atomic<bool> playback_armed_{false};
    char desc_cache_[96]{ "closed" };
    bool open_ = false;
};

#if defined(_WIN32)
/* WASAPI loopback capture (cl_wasapi_loopback.cpp): planar 24-bit-in-int32 frames into `ring` */
class WasapiLoopback {
public:
    WasapiLoopback();
    ~WasapiLoopback();
    bool start(LocalRing &ring, uint16_t channels, uint32_t sample_rate, std::string &err);
    void stop();
    double clock_ppm() const;
    uint64_t packets() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif

} /* namespace crosslink */
#endif
