/*
 * CrossLink v1.2.0-unified Stagebox Sync & Personal Stage Monitor Client:
 *   1. CSPL2 (:50211) 256-ch HMAC-SHA256-64 Manifest Listener -> live 256-channel track name sync
 *      into CrossLink_Broadcast_Tap (obs-lanvid.dll), CrossLinkAsioV2.dll (ASIOGetChannelInfo), and Studio UI.
 *   2. CIEM2 / ULAC-IEM (:50212) Personal Stage Monitor Client -> signed HMAC-SHA256-64 Aux/IEM 1..16
 *      subscription, native 24-sample (0.50 ms @ 48 kHz) libulac256 v1.9.0 superframe decoding, and
 *      zero-latency 1+1 Twin-Tail packet-loss recovery (0 heap allocations in audio decode path).
 */
#ifndef CROSSLINK_STAGEBOX_SYNC_HPP
#define CROSSLINK_STAGEBOX_SYNC_HPP

#include "chrono/chrono_tandem.h"
#include "crosslink/cl_virtual_shm.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace crosslink {

struct StageboxSyncConfig {
    bool        cspl2_enabled      = true;
    bool        require_hmac       = true;
    uint16_t    cspl2_port         = CHRONO_PORT_MANIFEST; /* 50211 */
    uint8_t     iem_bus            = 0u;                   /* 0 = OFF, 1..16 = Aux/IEM 1..16 */
    uint8_t     iem_frame_samples  = 24u;                  /* 24 (0.50 ms) or 48 (1.00 ms) */
    uint8_t     iem_profile        = 0u;                   /* 0 = L0 Lossless .. 2 = L2 */
    uint16_t    iem_port           = CHRONO_PORT_ULAC_IEM; /* 50212 */
    std::string stagebox_ip;
    uint8_t     key32[CHRONO_TANDEM_KEY_BYTES]{};
    bool        has_key            = false;
    ClBroadcastTapBlock *tap_block = nullptr;              /* live Slot 3 tap to populate ch_names[256][16] */
    std::function<void(const int32_t *l, const int32_t *r, uint32_t frames)> on_iem_stereo;
};

struct StageboxSyncStats {
    bool     cspl2_online        = false;
    uint64_t cspl2_rx_manifests  = 0u;
    uint64_t cspl2_auth_rejected = 0u;
    uint32_t synced_names_count  = 0u;
    uint16_t cspl2_local_port    = 0u;

    bool     iem_online          = false;
    uint8_t  iem_bus             = 0u;
    uint8_t  iem_frame_samples   = 0u;
    uint16_t iem_local_port      = 0u;
    uint64_t iem_rx_packets      = 0u;
    uint64_t iem_rx_frames       = 0u;
    uint64_t iem_twintail_healed = 0u;
    uint64_t iem_dropouts        = 0u;
    float    iem_peak_l_dbfs     = -120.0f;
    float    iem_peak_r_dbfs     = -120.0f;
};

class StageboxSyncClient {
public:
    StageboxSyncClient();
    ~StageboxSyncClient();
    StageboxSyncClient(const StageboxSyncClient &) = delete;
    StageboxSyncClient &operator=(const StageboxSyncClient &) = delete;

    bool start(const StageboxSyncConfig &cfg);
    void stop();
    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    void update_stagebox_ip(const std::string &ip);
    void set_auth_key(const uint8_t *key32, bool require_hmac) noexcept;

    /* Lock-free O(1) read of synced stage channel name ("" if none received yet) */
    bool get_channel_name(uint32_t ch, char out16[16]) const noexcept;

    StageboxSyncStats stats() const noexcept;

private:
    void worker_main();

    std::atomic<bool>     running_{false};
    std::atomic<bool>     quit_{false};
    std::atomic<bool>     cspl2_online_{false};
    std::atomic<bool>     iem_online_{false};
    std::atomic<bool>     req_hmac_{true};
    std::atomic<uint16_t> cspl2_local_port_{0u};
    std::atomic<uint16_t> iem_local_port_{0u};
    std::atomic<uint64_t> cspl2_rx_{0u}, cspl2_rej_{0u};
    std::atomic<uint32_t> names_cnt_{0u};
    std::atomic<uint8_t>  iem_rx_fsmp_{0u};
    std::atomic<uint64_t> iem_pkts_{0u}, iem_frames_{0u}, iem_healed_{0u}, iem_drops_{0u};
    std::atomic<float>    iem_pk_l_{-120.0f}, iem_pk_r_{-120.0f};
    std::atomic<uint64_t> nonce_gen_{1u};

    /* SeqLock-protected 256 x 16 channel label table for O(1) UI / driver reads */
    alignas(64) mutable std::atomic<uint32_t> names_seq_{0u};
    char                                      names_[CL_TAP_MAX_CH][16]{};
    uint64_t                                  names_mask_[4]{};

    mutable std::mutex   cfg_m_;
    StageboxSyncConfig   cfg_;
    uint32_t             stage_ip_be_ = 0u;
    uint8_t              key32_[CHRONO_TANDEM_KEY_BYTES]{};

#if defined(_WIN32)
    uintptr_t sock_cspl_ = ~static_cast<uintptr_t>(0);
    uintptr_t sock_iem_  = ~static_cast<uintptr_t>(0);
#else
    int       sock_cspl_ = -1;
    int       sock_iem_  = -1;
#endif
    std::thread th_;
};

} /* namespace crosslink */
#endif
