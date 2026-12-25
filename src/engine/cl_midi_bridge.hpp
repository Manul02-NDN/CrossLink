/*
 * CrossLink v1.2.0-unified Built-in Virtual MIDI Loopback <-> LAN MIDI2 (:50215) Hub Bridge.
 *
 * Powered by ulac/ulac_midi.h (LVSP v1 'L','V' 0x8 + CrossLink v1 'C','L' 0x5, 16-event redundancy ring,
 * 1024-event sliding-window deduplicator, HMAC-SHA256-64 + 64-batch anti-replay, UlacMidiDejitterQueue).
 * Bridges system MIDI ports (WinMM on Windows, CoreMIDI on macOS) and engine queues bidirectionally to
 * ChronoOS LAN MIDI Hub (Multicast 239.255.50.215:50215 + Dynamic Unicast CMID subscription on :50215).
 */
#ifndef CROSSLINK_MIDI_BRIDGE_HPP
#define CROSSLINK_MIDI_BRIDGE_HPP

#include "chrono/chrono_tandem.h"
#include "ulac/ulac_midi.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace crosslink {

enum class MidiBridgeMode : uint8_t {
    Direct      = 0u, /* Direct Ultra-Low Latency (~1 ms dejitter target) */
    AudioSynced = 1u  /* Audio-Synced (tracks session buffer_ms @ 48/96 kHz) */
};

struct MidiBridgeConfig {
    bool           enabled        = false;
    MidiBridgeMode mode           = MidiBridgeMode::Direct;
    bool           multicast      = false;
    bool           require_hmac   = true;
    uint16_t       hub_port       = ULAC_MIDI_DEFAULT_PORT; /* 50215 */
    uint32_t       sample_rate    = 48000u;
    double         buffer_ms      = 12.0;
    std::string    stagebox_ip;   /* IPv4 or IPv4:Port */
    std::string    local_nic_ip;
    std::string    port_in;       /* "" / "auto" / "off" / device name substring */
    std::string    port_out;      /* "" / "auto" / "off" / device name substring */
    std::string    node_name      = "CrossLink";
    uint8_t        key32[ULAC_MIDI_KEY_BYTES]{};
    bool           has_key        = false;
};

struct MidiBridgeStats {
    bool     running       = false;
    bool     hub_online    = false;
    bool     hmac_active   = false;
    uint16_t local_port    = 0u;
    uint64_t tx_events     = 0u;
    uint64_t tx_packets    = 0u;
    uint64_t rx_events     = 0u;
    uint64_t rx_packets    = 0u;
    uint64_t rx_dedup      = 0u;
    uint64_t auth_failures = 0u;
    uint64_t sub_acks      = 0u;
    char     in_backend[48]{};
    char     out_backend[48]{};
};

class LanMidiBridge {
public:
    LanMidiBridge();
    ~LanMidiBridge();
    LanMidiBridge(const LanMidiBridge &) = delete;
    LanMidiBridge &operator=(const LanMidiBridge &) = delete;

    static std::vector<std::string> list_inputs();
    static std::vector<std::string> list_outputs();

    bool start(const MidiBridgeConfig &cfg);
    void stop();
    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    void update_stagebox_ip(const std::string &ip, uint16_t port = ULAC_MIDI_DEFAULT_PORT);
    void set_auth_key(const uint8_t *key32, bool require_hmac) noexcept;

    /* Lock-free injection & polling (0 heap allocations!) */
    bool   inject_event(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_idx = 0u, uint64_t media_ts_us = 0u) noexcept;
    size_t poll_events(ulac::midi::UlacMidiEvent *out, size_t max_events) noexcept;

    MidiBridgeStats stats() const noexcept;

    /* Internal callback hook for OS MIDI IN */
    void on_os_midi_in(uint8_t status, uint8_t d1, uint8_t d2, uint64_t ts_us) noexcept;

private:
    struct RawEv {
        uint64_t ts_us;
        uint8_t  status;
        uint8_t  d1;
        uint8_t  d2;
        uint8_t  port;
    };

    template <typename T, size_t Cap>
    class SpscRing {
    public:
        bool push(const T &v) noexcept {
            const uint32_t w = w_.load(std::memory_order_relaxed);
            const uint32_t r = r_.load(std::memory_order_acquire);
            if (w - r >= Cap) return false;
            buf_[w & (Cap - 1u)] = v;
            w_.store(w + 1u, std::memory_order_release);
            return true;
        }
        bool pop(T &out) noexcept {
            const uint32_t r = r_.load(std::memory_order_relaxed);
            const uint32_t w = w_.load(std::memory_order_acquire);
            if (r == w) return false;
            out = buf_[r & (Cap - 1u)];
            r_.store(r + 1u, std::memory_order_release);
            return true;
        }
        void clear() noexcept { r_.store(w_.load(std::memory_order_acquire), std::memory_order_release); }
    private:
        alignas(64) std::atomic<uint32_t> w_{0u};
        alignas(64) std::atomic<uint32_t> r_{0u};
        std::array<T, Cap> buf_{};
    };

    void worker_main();
    bool open_os_ports();
    void close_os_ports();
    void send_os_midi_out(uint8_t status, uint8_t d1, uint8_t d2) noexcept;

    std::atomic<bool>     running_{false};
    std::atomic<bool>     quit_{false};
    std::atomic<bool>     hub_online_{false};
    std::atomic<bool>     has_key_{false};
    std::atomic<bool>     req_hmac_{true};
    std::atomic<uint32_t> key_epoch_{1u};
    std::atomic<uint16_t> local_port_{0u};
    std::atomic<uint64_t> tx_ev_{0u}, tx_pkt_{0u}, rx_ev_{0u}, rx_pkt_{0u}, rx_dedup_{0u}, auth_fail_{0u}, sub_acks_{0u};

    SpscRing<RawEv, 1024>                     in_ring_;
    SpscRing<ulac::midi::UlacMidiEvent, 1024> out_ring_;

    mutable std::mutex cfg_m_;
    MidiBridgeConfig   cfg_;
    uint32_t           hub_ip_be_ = 0u;
    uint16_t           hub_port_  = ULAC_MIDI_DEFAULT_PORT;
    uint8_t            key32_[ULAC_MIDI_KEY_BYTES]{};
    char               in_backend_[48]{};
    char               out_backend_[48]{};

#if defined(_WIN32)
    uintptr_t sock_    = ~static_cast<uintptr_t>(0);
    void     *h_midi_in_  = nullptr;
    void     *h_midi_out_ = nullptr;
#else
    int       sock_    = -1;
#if defined(__APPLE__)
    uint32_t  cm_client_ = 0u;
    uint32_t  cm_src_    = 0u;
    uint32_t  cm_dst_    = 0u;
#endif
#endif
    std::thread th_;
};

} /* namespace crosslink */
#endif
