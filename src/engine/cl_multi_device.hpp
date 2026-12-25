/*
 * CrossLink v1.3.0-fabric Multi-Device Rack & Sparse Lock-Free LocalPatchbay
 *
 *  - Enumerates all 3 permanent Virtual SHM buses (CrossLink_Virtual_System, CrossLink_DAW_Direct,
 *    CrossLink_Broadcast_Tap) plus live OS physical devices (WASAPI Shared/Exclusive/Loopback, ASIO,
 *    CoreAudio HAL, ALSA).
 *  - Supports up to 8 simultaneous local I/O slots per PC: 1 clock master + up to 7 secondary slots
 *    synchronized via preallocated lock-free SPSC rings and libulac256 v1.9.0 PolyphaseAsrc (rt_alloc == 0).
 *  - Sparse SeqLock/RCU LocalPatchbay: routes between any local device inputs + LAN Trunk RX (1..256)
 *    and any local device outputs + LAN Trunk TX (1..256) with 1:1, Split, Summing Mix, Gain Trim
 *    (-60..+12 dB), Mute, Phase Invert, bit-exact 0.0 dB Unity pass-through (max_err == 0), and
 *    automatic Silent-Skip active_tx_mask[4].
 */
#ifndef CROSSLINK_MULTI_DEVICE_HPP
#define CROSSLINK_MULTI_DEVICE_HPP

#include "chrono/chrono_fabric.h"
#include "cl_audio_io.hpp"
#include "cl_seqlock.hpp"
#include "ulac_asrc.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace crosslink {

constexpr uint32_t kMaxLocalSlots       = CHRONO_FABRIC_LOCAL_SLOTS; /* 8 */
constexpr uint32_t kMaxLocalPatchRoutes = 512u;
constexpr uint8_t  kDevIdLanTrunk       = 250u; /* Virtual endpoint ID for LAN Trunk TX/RX 1..256 */

struct LocalDeviceDesc {
    uint8_t  dev_id          = 0u;
    uint8_t  kind            = 0u; /* chrono::fabric::DeviceKind */
    uint16_t in_channels     = 0u;
    uint16_t out_channels    = 0u;
    bool     is_virtual      = false;
    bool     is_attached     = false;
    bool     is_primary_out  = false;
    bool     is_clock_master = false;
    double   asrc_ppm        = 0.0;
    float    peak_dbfs       = -120.0f;
    std::string name;
    std::string backend;
};

struct LocalRouteEntry {
    uint8_t  src_dev_id   = 0u;   /* 0..7 local slot or kDevIdLanTrunk (250) */
    uint16_t src_ch       = 0u;   /* 0-based channel */
    uint8_t  dst_dev_id   = 0u;   /* 0..7 local slot or kDevIdLanTrunk (250) */
    uint16_t dst_ch       = 0u;   /* 0-based channel */
    int16_t  gain_db_x10  = 0;    /* -600..+120; 0 = Unity bit-exact */
    uint8_t  flags        = CHRONO_ROUTE_FLAG_ACTIVE;
    char     label[24]{};
};

struct LocalPatchSnapshot {
    uint32_t        count = 0u;
    uint32_t        revision = 0u;
    uint64_t        active_tx_mask[4]{}; /* Silent-Skip bitmask for LAN Trunk TX 0..255 */
    uint8_t         pfl_active = 0u;     /* 1 when any PFL Solo channel is active */
    uint8_t         pfl_src_dev = 0u;
    uint16_t        pfl_src_ch = 0u;
    uint8_t         pfl_mon_dev = 3u;    /* Primary Audio Output slot for non-destructive PFL */
    LocalRouteEntry routes[kMaxLocalPatchRoutes]{};
};

class LocalPatchbay {
public:
    LocalPatchbay();

    void clear();
    /* Returns false if Feedback Loop Guard blocks self-loop / cycle (unless force_override == true) */
    bool add_route(const LocalRouteEntry &r, bool force_override = false);
    bool remove_route(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch);
    void paint_diagonal(uint8_t src_dev, uint16_t src_ch0, uint8_t dst_dev, uint16_t dst_ch0,
                        uint16_t count, bool erase, bool force_override = false);
    bool set_route_trim(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch, int16_t gain_db_x10);
    bool toggle_route_phase(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch);
    void set_monitor_pair(uint8_t src_dev, uint16_t src_ch_l, uint16_t src_ch_r, uint8_t primary_out_dev);
    void set_identity_trunk(uint8_t dev_id, uint16_t ch_count);

    /* Non-destructive PFL Solo Bus (routes to Primary Monitor Out without muting ASIO/DAW/OBS/LAN!) */
    void set_pfl_solo(bool active, uint8_t src_dev, uint16_t src_ch, uint8_t monitor_dev);
    void clear_pfl_solo();

    /* Feedback Loop Guard (enabled by default; blocks direct self-loop & 2-hop A->B->A cycle) */
    void set_loop_guard(bool enabled) noexcept;
    bool loop_guard_enabled() const noexcept;

    /* 4 Quick Matrix Snapshots (A=0, B=1, C=2, D=3) */
    bool save_quick_scene(uint8_t slot_idx);
    bool recall_quick_scene(uint8_t slot_idx);
    bool quick_scene_occupied(uint8_t slot_idx) const;

    /* Custom channel labels */
    void        set_channel_label(uint8_t dev_id, uint16_t ch, const std::string &lbl);
    std::string get_channel_label(uint8_t dev_id, uint16_t ch) const;

    LocalPatchSnapshot snapshot() const noexcept;
    uint32_t           revision() const noexcept;

    /*
     * Hard-RT Zero-Allocation block router:
     *   in_ptrs[slot]  -> planar int32_t [ch * stride + n] (or nullptr if unused)
     *   out_ptrs[slot] -> planar int32_t [ch * stride + n] (zeroed before summing)
     *   lan_rx / lan_tx -> planar int32_t [256 * stride]
     * Single unity route (gain_db_x10 == 0, !PHASE_INV, !MUTE) copies int32_t bit-exact (max_err == 0).
     */
    static void apply_rt(const LocalPatchSnapshot &snap,
                         const int32_t *const *in_ptrs, const uint16_t *in_ch,
                         int32_t *const *out_ptrs, const uint16_t *out_ch,
                         uint32_t slot_count,
                         const int32_t *lan_rx, uint16_t lan_rx_ch,
                         int32_t *lan_tx, uint16_t lan_tx_ch,
                         uint32_t frames, uint32_t stride) noexcept;

private:
    bool would_create_feedback_loop_locked(const LocalRouteEntry &r) const noexcept;
    void publish_locked();
    mutable std::mutex                    m_;
    LocalPatchSnapshot                    edit_{};
    SeqLock<LocalPatchSnapshot>           live_;
    std::atomic<bool>                     loop_guard_{true};
    std::array<LocalPatchSnapshot, 4>     quick_scenes_{};
    std::array<bool, 4>                   quick_scene_valid_{};
    std::array<std::string, 512>          ch_labels_{};
};

/*
 * MultiDeviceRack: manages up to 8 simultaneous local I/O slots (3 virtual buses + up to 5 physical
 * soundcards) with preallocated PolyphaseAsrc on every secondary clock domain (rt_alloc == 0).
 */
class MultiDeviceRack {
public:
    MultiDeviceRack();
    ~MultiDeviceRack();

    static std::vector<LocalDeviceDesc> enumerate_audio_devices();

    /* Non-RT configuration (preallocates all PolyphaseAsrc & scratch buffers) */
    bool configure_slot(uint8_t slot_id, const LocalDeviceDesc &desc,
                        uint32_t sample_rate, uint32_t max_block_frames,
                        bool open_hardware, std::string &err);
    void detach_slot(uint8_t slot_id);
    bool set_primary_output(const std::string &device_name, const std::string &backend,
                            uint16_t channels, uint32_t sample_rate, std::string &err);
    void set_master_clock_slot(uint8_t slot_id) noexcept;
    uint8_t master_clock_slot() const noexcept { return master_clock_slot_.load(std::memory_order_acquire); }
    void set_slot_drift_ppm(uint8_t slot_id, double ppm) noexcept;

    /* Hard-RT Zero-Allocation tick for a secondary slot with drift (runs preallocated PolyphaseAsrc) */
    uint32_t process_slot_input_rt(uint8_t slot_id, const int32_t *in_planar,
                                   uint32_t in_frames, uint32_t in_stride,
                                   int32_t *out_planar, uint32_t out_cap_frames,
                                   uint32_t out_stride) noexcept;

    LocalPatchbay &patchbay() noexcept { return patch_; }
    const LocalPatchbay &patchbay() const noexcept { return patch_; }

    std::vector<LocalDeviceDesc> list_slots() const;
    uint8_t primary_output_slot() const noexcept { return primary_out_slot_.load(std::memory_order_acquire); }
    uint64_t total_xruns() const noexcept;

private:
    struct SlotState {
        LocalDeviceDesc          desc{};
        std::unique_ptr<AudioIo> io;
        ulac::sync::PolyphaseAsrc asrc;
        std::atomic<double>      drift_ppm{0.0};
        uint32_t                 max_ch = 0u;
        uint32_t                 max_frames = 0u;
        uint64_t                 xruns = 0u;
    };

    mutable std::mutex                       m_;
    std::array<SlotState, kMaxLocalSlots>    slots_;
    std::atomic<uint8_t>                     primary_out_slot_{3u}; /* slot 3 = default physical output */
    std::atomic<uint8_t>                     master_clock_slot_{0u}; /* explicit MASTER CLOCK domain */
    LocalPatchbay                            patch_;
};

} /* namespace crosslink */
#endif /* CROSSLINK_MULTI_DEVICE_HPP */
