#include "server/audio_server_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "common/clock.hpp"
#include "common/rt_thread.hpp"
#include "crosslink/crosslink_sdk.h"
#include "platform/app_paths.hpp"

namespace cls {

namespace {

constexpr double kTwoPi = 6.28318530717958647692;

bool contains_ci(const std::string& s, const char* needle) {
    std::string a = s;
    std::string b = needle;
    auto low = [](std::string& str) {
        for (char& c : str) {
            if (static_cast<unsigned char>(c) < 128) c = char(std::tolower(static_cast<unsigned char>(c)));
        }
    };
    low(a);
    low(b);
    return a.find(b) != std::string::npos;
}

bool is_crosslink_virtual_device(const std::string& name) {
    return contains_ci(name, "crosslink virtual");
}

}  // namespace

cl::AudioCodecProfile AudioServerEngine::to_crosslink_codec(AudioCodecMode mode, int bitrate_kbps) {
    switch (mode) {
        case AudioCodecMode::kPcm16: return cl::AudioCodecProfile::kPcm16;
        case AudioCodecMode::kPcm24: return cl::AudioCodecProfile::kPcm24;
        case AudioCodecMode::kPcm32f: return cl::AudioCodecProfile::kPcm32F;
        case AudioCodecMode::kOpusLL:
        case AudioCodecMode::kImaAdpcm:
            return cl::audio_codec_profile_from_bitrate(std::clamp(bitrate_kbps, 64, 256));
    }
    return cl::AudioCodecProfile::kPcm24;
}

double AudioServerEngine::estimate_bandwidth_mbps(const ServerSettings& s, int active_channels) {
    const int ch = std::max(1, active_channels);
    const double sr = double(s.sample_rate > 0 ? s.sample_rate : 48000);
    double kbps_per_ch = 0.0;
    switch (s.codec) {
        case AudioCodecMode::kPcm16: kbps_per_ch = (sr * 16.0) / 1000.0; break;
        case AudioCodecMode::kPcm24: kbps_per_ch = (sr * 24.0) / 1000.0; break;
        case AudioCodecMode::kPcm32f: kbps_per_ch = (sr * 32.0) / 1000.0; break;
        case AudioCodecMode::kOpusLL:
        case AudioCodecMode::kImaAdpcm:
            kbps_per_ch = double(std::clamp(s.bitrate_kbps_per_ch, 64, 256));
            break;
    }
    double mbps = (kbps_per_ch * double(ch)) / 1000.0;
    if (s.wifi_redundancy && s.transport == TransportMode::kClapV1Udp) {
        mbps *= 2.0;  // 1+1 staggered duplicate stream
    }
    return mbps;
}

std::string AudioServerEngine::codec_display_name(AudioCodecMode mode) {
    switch (mode) {
        case AudioCodecMode::kPcm16: return "PCM 16";
        case AudioCodecMode::kPcm24: return "PCM 24";
        case AudioCodecMode::kPcm32f: return "PCM 32f";
        case AudioCodecMode::kOpusLL: return "Opus LL";
        case AudioCodecMode::kImaAdpcm: return "IMA-ADPCM";
    }
    return "PCM 24";
}

std::string AudioServerEngine::codec_subtitle(AudioCodecMode mode, int bitrate_kbps, int sample_rate) {
    switch (mode) {
        case AudioCodecMode::kPcm16: return "PCM 16-bit LE · Компактний без втрат (-50%)";
        case AudioCodecMode::kPcm24: return "PCM 24-bit Packed · Студійний без втрат (-25%)";
        case AudioCodecMode::kPcm32f: return "PCM 32-bit IEEE Float · Повна точність";
        case AudioCodecMode::kOpusLL:
            if (sample_rate == 48000) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "Opus CELT 2.5 мс · Fullband · %d кбіт/с/кан.", bitrate_kbps);
                return buf;
            }
            return "Opus LL (на 96 кГц авто-перехід у IMA-ADPCM)";
        case AudioCodecMode::kImaAdpcm: {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "IMA-ADPCM 4/5-біт · %d кбіт/с/кан.", bitrate_kbps);
            return buf;
        }
    }
    return {};
}

std::string AudioServerEngine::reliability_ladder_desc(int latency_ms) {
    if (latency_ms <= 10) return "Ultra-Low (0.5–1 мс · XOR FEC 1+1 / 2+1)";
    if (latency_ms <= 100) return "Balanced / Live (2.5–5 мс · XOR FEC 4+1 + NACK)";
    return "High-Reliability (10–20 мс · інтерлівінг FEC + NACK + дублі)";
}

AudioServerEngine::AudioServerEngine(std::filesystem::path state_path)
    : state_path_(state_path.empty() ? get_default_state_path() : std::move(state_path)) {
    cl_init();
    local_origin_id_ = uint32_t(cl::now_us() & 0xFFFFFFFFu);
    if (local_origin_id_ == 0) local_origin_id_ = 0x434C5302u;
    grid_rx_ring_.configure(kMaxBridgeChannels);
}

AudioServerEngine::~AudioServerEngine() {
    stop();
    cl_shutdown();
}

std::string AudioServerEngine::local_host_name() const {
    const std::string n = cl::local_device_name();
    return n.empty() ? "CrossLink Server" : n;
}

std::string AudioServerEngine::local_os_name() const {
    return cl::local_os_name();
}

std::string AudioServerEngine::local_primary_ip() const {
    return detect_primary_ipv4();
}

void AudioServerEngine::refresh_hardware() {
    auto os_audio = enumerate_os_audio_devices();
    auto nics = enumerate_os_network_adapters(false);
    auto l2 = cl::grid::list_l2_adapters();

    std::lock_guard<std::mutex> lk(state_mu_);
    os_nics_ = std::move(nics);
    l2_adapters_ = std::move(l2);

    std::vector<PhysicalAudioEndpoint> next;
    for (const auto& d : os_audio) {
        if (is_crosslink_virtual_device(d.name)) continue;
        if (d.input_channels <= 0 && d.output_channels <= 0) continue;

        PhysicalAudioEndpoint ep;
        ep.uid = d.uid;
        ep.name = d.name;
        ep.backend = d.backend;
        ep.input_channels = d.input_channels;
        ep.output_channels = d.output_channels;
        ep.sample_rate = d.sample_rate;
        ep.is_asio = d.is_asio;
        ep.is_default_in = d.is_default_in;
        ep.is_default_out = d.is_default_out;

        if (has_saved_device_selection_) {
            ep.enabled = enabled_uids_.count(d.uid) > 0;
        } else {
            // Out-of-the-box: automatically bridge OS default physical input & output into CrossLink!
            ep.enabled = (d.is_default_in || d.is_default_out);
            if (ep.enabled) enabled_uids_.insert(d.uid);
        }
        next.push_back(std::move(ep));
    }

    // Fallback if OS didn't tag default in/out: enable first physical device
    if (!has_saved_device_selection_ && enabled_uids_.empty() && !next.empty()) {
        next[0].enabled = true;
        enabled_uids_.insert(next[0].uid);
    }

    phys_devices_ = std::move(next);
    if (running_.load(std::memory_order_acquire)) {
        rebuild_physical_bridge_locked();
    }
}

void AudioServerEngine::rebuild_physical_bridge_locked() {
    matrix_.clear_slots();
    matrix_.clear_crosspoints();
    matrix_.set_feedback_guard(true);
    matrix_.set_buffer_size(settings_.io_buffer_frames);

    // Count mapped TX (inputs -> protocol) and RX (protocol -> outputs) channels across enabled physical devices
    int tx_cursor = 0;
    int rx_cursor = 0;
    int slot_cursor = 1;

    for (auto& d : phys_devices_) {
        d.matrix_slot_id = -1;
        d.tx_ch_start = -1;
        d.tx_ch_count = 0;
        d.rx_ch_start = -1;
        d.rx_ch_count = 0;
        if (!d.enabled) continue;
        if (slot_cursor > kMaxPhysicalBridgeDevices) {
            d.enabled = false;
            enabled_uids_.erase(d.uid);
            continue;
        }
        const int in_ch = std::min(d.input_channels, std::max(0, kMaxBridgeChannels - tx_cursor));
        const int out_ch = std::min(d.output_channels, std::max(0, kMaxBridgeChannels - rx_cursor));
        if (in_ch <= 0 && out_ch <= 0) continue;

        d.matrix_slot_id = slot_cursor++;
        if (in_ch > 0) {
            d.tx_ch_start = tx_cursor;
            d.tx_ch_count = in_ch;
            tx_cursor += in_ch;
        }
        if (out_ch > 0) {
            d.rx_ch_start = rx_cursor;
            d.rx_ch_count = out_ch;
            rx_cursor += out_ch;
        }
    }

    mapped_tx_channels_ = tx_cursor;
    mapped_rx_channels_ = rx_cursor;
    const int net_ch = std::clamp(std::max(2, std::max(tx_cursor, rx_cursor)), 2, kMaxBridgeChannels);

    // Slot 0: Native CrossLink Protocol Bus (Network AoIP / Grid L2)
    cl::MatrixSlotConfig net;
    net.id = 0;
    net.type = cl::MatrixSlotType::kNetworkAoip;
    net.role = cl::MatrixSlotRole::kDuplex;
    net.name = "CrossLink Protocol Bus";
    net.channels = net_ch;
    net.buffer_size = settings_.io_buffer_frames;
    net.active = true;
    matrix_.add_slot(net);

    // Slots 1..7: Active Physical OS Audio Interfaces (CoreAudio / WASAPI / ASIO / ALSA)
    for (const auto& d : phys_devices_) {
        if (d.matrix_slot_id < 1) continue;
        cl::MatrixSlotConfig sc;
        sc.id = d.matrix_slot_id;
        sc.type = d.is_asio ? cl::MatrixSlotType::kExternalAsio : cl::MatrixSlotType::kSystemAudio;
        if (d.tx_ch_count > 0 && d.rx_ch_count > 0) sc.role = cl::MatrixSlotRole::kDuplex;
        else if (d.tx_ch_count > 0) sc.role = cl::MatrixSlotRole::kInput;
        else sc.role = cl::MatrixSlotRole::kOutput;
        sc.name = d.name;
        sc.device_id = d.uid;
        sc.channels = std::max(1, std::max(d.tx_ch_count, d.rx_ch_count));
        sc.buffer_size = settings_.io_buffer_frames;
        sc.active = true;
        matrix_.add_slot(sc);

        // Automatic 1:1 physical input -> CrossLink TX protocol channels
        for (int c = 0; c < d.tx_ch_count; ++c) {
            matrix_.set_crosspoint(d.matrix_slot_id, c, 0, d.tx_ch_start + c, 0.0f, false);
        }
        // Automatic 1:1 CrossLink RX protocol channels -> physical output
        for (int c = 0; c < d.rx_ch_count; ++c) {
            matrix_.set_crosspoint(0, d.rx_ch_start + c, d.matrix_slot_id, c, 0.0f, false);
        }
    }

    // Wire Slot 0 I/O directly to active CrossLink transport (lock-free transport check, never locks state_mu_!)
    matrix_.set_network_io(
        [this](const float* const* planes, uint32_t channels, uint32_t frames) {
            const auto tr = TransportMode(active_transport_.load(std::memory_order_acquire));
            if (tr == TransportMode::kGridL2Ethernet) {
                std::unique_lock<std::mutex> glk(grid_mu_, std::try_to_lock);
                if (!glk.owns_lock() || !grid_node_) return;
                const uint32_t ts_lo = uint32_t(matrix_.frames_mixed() & 0xFFFFFFFFu);
                if (!grid_node_->active_tx_routes().empty()) {
                    grid_node_->push_routed_audio(planes, uint16_t(channels), uint16_t(frames), ts_lo);
                } else if (!grid_controller_mac_.is_zero()) {
                    grid_node_->send_audio_direct(grid_controller_mac_, 0, planes, 0, 0, uint16_t(channels),
                                                  uint16_t(frames), ts_lo);
                }
            } else {
                std::unique_lock<std::mutex> nlk(net_mu_, std::try_to_lock);
                if (!nlk.owns_lock() || !ctrl_sender_) return;
                for (uint32_t ch = 0; ch < channels; ++ch) {
                    if (planes[ch]) {
                        ctrl_sender_->push_audio_channel(uint16_t(ch), planes[ch], frames,
                                                         cl::AudioFormat2::kFloat32);
                    }
                }
                ctrl_sender_->service_control_try();
            }
        },
        [this](float* const* planes, uint32_t channels, uint32_t frames) {
            const auto tr = TransportMode(active_transport_.load(std::memory_order_acquire));
            if (tr == TransportMode::kGridL2Ethernet) {
                grid_rx_ring_.read_primed(planes, channels, frames, frames * 2);
            } else {
                std::unique_lock<std::mutex> nlk(net_mu_, std::try_to_lock);
                if (nlk.owns_lock() && aoip_rx_) {
                    aoip_rx_->pop_audio_multichannel_planar(planes, channels, frames);
                }
            }
        });
}

void AudioServerEngine::restart_discovery_responder(const ServerSettings& s) {
    if (discovery_responder_) {
        discovery_responder_->stop();
        discovery_responder_.reset();
    }
    discovery_responder_ = std::make_unique<cl::AudioDiscoveryResponder>();
    discovery_responder_->set_network_interfaces(s.primary_nic_ip, s.secondary_nic_ip);
    discovery_responder_->set_aoip_provider([this]() {
        std::lock_guard<std::mutex> lk(state_mu_);
        cl::AoipAnnounce a;
        a.enabled = true;
        a.hostname = cl::local_host_name();
        std::string summary;
        int active_cnt = 0;
        for (const auto& d : phys_devices_) {
            if (!d.enabled) continue;
            if (active_cnt > 0 && active_cnt < 2) summary += " + ";
            if (active_cnt < 2) summary += d.name;
            ++active_cnt;
        }
        if (active_cnt > 2) summary += " (+" + std::to_string(active_cnt - 2) + ")";
        a.audio_driver = summary.empty() ? "CrossLink Server" : ("CrossLink Server · " + summary);
        a.driver_connected = (active_cnt > 0);
        a.channels = uint16_t(std::clamp(std::max(2, std::max(mapped_tx_channels_, mapped_rx_channels_)), 2,
                                         kMaxBridgeChannels));
        a.rx_port = settings_.aoip_rx_port;
        a.tx_port = settings_.aoip_tx_port;
        a.duplex = true;
        return a;
    });
    discovery_responder_->start(s.aoip_rx_port, "CrossLink Server (" + local_host_name() + ")",
                                s.discovery_port);
}

bool AudioServerEngine::start() {
    if (running_.load(std::memory_order_acquire)) return true;

    PersistedState saved;
    const bool loaded = load_persisted_state(state_path_, saved);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (loaded) {
            settings_ = saved.settings;
            ui_prefs_ = saved.ui;
            has_saved_device_selection_ = saved.has_saved_device_selection;
            enabled_uids_.clear();
            for (const auto& uid : saved.enabled_device_uids) enabled_uids_.insert(uid);
        }
    }

    refresh_hardware();

    ServerSettings init_s;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        active_transport_.store(int(settings_.transport), std::memory_order_release);
        cl_set_simd_enabled(settings_.simd_enabled ? 1 : 0);
        rebuild_physical_bridge_locked();
        restart_aoip_receiver_locked();
        restart_grid_node_locked();

        if (!settings_.manual_controller_ip.empty()) {
            restart_controller_sender_locked(settings_.manual_controller_ip,
                                             settings_.manual_controller_port ? settings_.manual_controller_port
                                                                              : settings_.aoip_tx_port,
                                             "CrossLink Controller");
        }
        init_s = settings_;
    }
    restart_discovery_responder(init_s);

    matrix_.start();
    stop_req_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    service_thread_ = std::thread([this]() { server_loop(); });

    scan_for_controllers_async();
    return true;
}

void AudioServerEngine::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;

    stop_channel_test();
    stop_req_.store(true, std::memory_order_release);
    if (service_thread_.joinable()) service_thread_.join();
    if (disc_thread_.joinable()) disc_thread_.join();

    if (discovery_responder_) {
        discovery_responder_->stop();
        discovery_responder_.reset();
    }
    aoip_rx_stop_.store(true, std::memory_order_release);
    if (aoip_rx_thread_.joinable()) aoip_rx_thread_.join();
    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        ctrl_sender_.reset();
        aoip_rx_.reset();
    }
    {
        std::lock_guard<std::mutex> glk(grid_mu_);
        grid_node_.reset();
        grid_loopback_sw_.reset();
    }
    matrix_.stop();
    save_state();
}

std::vector<PhysicalAudioEndpoint> AudioServerEngine::physical_devices() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    auto out = phys_devices_;
    for (auto& d : out) {
        if (d.matrix_slot_id >= 1) {
            const auto st = matrix_.slot_status(d.matrix_slot_id);
            d.connected = st.connected;
            d.peak_in_dbfs = st.peak_in_dbfs;
            d.peak_out_dbfs = st.peak_out_dbfs;
            d.xruns = st.xruns;
            d.status_text = st.status_text;
        }
    }
    return out;
}

bool AudioServerEngine::set_physical_device_enabled(const std::string& uid, bool enabled) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        int currently_enabled = 0;
        for (const auto& d : phys_devices_) {
            if (d.enabled) ++currently_enabled;
        }
        for (auto& d : phys_devices_) {
            if (d.uid != uid) continue;
            if (d.enabled == enabled) return true;
            if (enabled && currently_enabled >= kMaxPhysicalBridgeDevices) return false;
            d.enabled = enabled;
            has_saved_device_selection_ = true;
            if (enabled) enabled_uids_.insert(uid);
            else enabled_uids_.erase(uid);
            changed = true;
            break;
        }
        if (changed) {
            rebuild_physical_bridge_locked();
            if (settings_.control_sync_enabled) broadcast_control_sync_locked();
        }
    }
    if (changed) save_state();
    return changed;
}

std::vector<OsNetAdapter> AudioServerEngine::network_adapters() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return os_nics_;
}

std::vector<cl::grid::L2AdapterInfo> AudioServerEngine::l2_adapters() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return l2_adapters_;
}

ServerSettings AudioServerEngine::settings() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return settings_;
}

void AudioServerEngine::apply_settings(const ServerSettings& next, bool broadcast_control_sync) {
    ServerSettings clean = next;
    clean.sample_rate = (clean.sample_rate == 96000) ? 96000 : 48000;
    clean.buffer_latency_ms = std::clamp(clean.buffer_latency_ms, 2, 2000);
    clean.bitrate_kbps_per_ch = std::clamp(clean.bitrate_kbps_per_ch, 64, 256);
    clean.wifi_stagger_us = std::clamp<uint32_t>(clean.wifi_stagger_us, 0, 10000);
    clean.underrun_prefill_pct = std::clamp(clean.underrun_prefill_pct, 10, 100);
    clean.mtu = std::clamp(clean.mtu, 512, 9000);
    clean.grid_vlan_id = std::clamp(clean.grid_vlan_id, 0, 4094);
    clean.grid_pcp = std::clamp(clean.grid_pcp, 0, 7);
    clean.grid_clock_priority = std::clamp(clean.grid_clock_priority, 0, 255);
    if (clean.io_buffer_frames != 128 && clean.io_buffer_frames != 256 && clean.io_buffer_frames != 512) {
        clean.io_buffer_frames = 256;
    }

    bool need_disc_restart = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const bool need_rx_restart = (clean.sample_rate != settings_.sample_rate ||
                                      clean.aoip_rx_port != settings_.aoip_rx_port ||
                                      clean.primary_nic_ip != settings_.primary_nic_ip);
        const bool need_tx_restart = (clean.sample_rate != settings_.sample_rate ||
                                      clean.mtu != settings_.mtu ||
                                      clean.primary_nic_ip != settings_.primary_nic_ip ||
                                      clean.secondary_nic_ip != settings_.secondary_nic_ip);
        need_disc_restart = (clean.discovery_port != settings_.discovery_port ||
                             clean.primary_nic_ip != settings_.primary_nic_ip ||
                             clean.secondary_nic_ip != settings_.secondary_nic_ip ||
                             clean.aoip_rx_port != settings_.aoip_rx_port);
        const bool need_grid_restart = (clean.transport != settings_.transport ||
                                        clean.grid_adapter_name != settings_.grid_adapter_name ||
                                        clean.sample_rate != settings_.sample_rate);
        const bool need_buf_update = (clean.io_buffer_frames != settings_.io_buffer_frames);

        settings_ = clean;
        active_transport_.store(int(settings_.transport), std::memory_order_release);
        cl_set_simd_enabled(settings_.simd_enabled ? 1 : 0);
        if (need_buf_update) matrix_.set_buffer_size(settings_.io_buffer_frames);

        const auto cp = to_crosslink_codec(settings_.codec, settings_.bitrate_kbps_per_ch);
        if (need_rx_restart) {
            restart_aoip_receiver_locked();
        } else {
            std::lock_guard<std::mutex> nlk(net_mu_);
            if (aoip_rx_) {
                aoip_rx_->set_latency_ms(uint32_t(settings_.buffer_latency_ms));
                aoip_rx_->set_adaptive_jitter(settings_.latency_mode == LatencyMode::kAdaptive);
                aoip_rx_->set_deterministic_playout(
                    settings_.clock_sync_mode == ClockSyncMode::kDeterministicPlayout);
                aoip_rx_->audio_matrix().set_atomic_frame_lock(settings_.atomic_frame_lock);
                aoip_rx_->audio_matrix().set_underrun_prefill(settings_.underrun_prefill,
                                                              uint32_t(settings_.underrun_prefill_pct));
            }
        }

        if (active_ctrl_linked_ && !active_ctrl_ip_.empty()) {
            if (need_tx_restart) {
                restart_controller_sender_locked(active_ctrl_ip_, active_ctrl_rx_port_, active_ctrl_name_);
            } else {
                std::lock_guard<std::mutex> nlk(net_mu_);
                if (ctrl_sender_) {
                    ctrl_sender_->set_latency_ms(uint32_t(settings_.buffer_latency_ms));
                    ctrl_sender_->set_audio_codec_profile(cp);
                    ctrl_sender_->set_wifi_redundancy(settings_.wifi_redundancy, settings_.wifi_stagger_us);
                    ctrl_sender_->set_network_interfaces(settings_.primary_nic_ip,
                                                         settings_.secondary_nic_ip);
                }
            }
        }

        {
            std::lock_guard<std::mutex> tlk(test_mu_);
            if (test_tx_) {
                test_tx_->set_latency_ms(uint32_t(settings_.buffer_latency_ms));
                test_tx_->set_audio_codec_profile(cp);
                test_tx_->set_wifi_redundancy(settings_.wifi_redundancy, settings_.wifi_stagger_us);
            }
            if (test_rx_) {
                test_rx_->set_latency_ms(uint32_t(settings_.buffer_latency_ms));
                test_rx_->set_adaptive_jitter(settings_.latency_mode == LatencyMode::kAdaptive);
                test_rx_->set_deterministic_playout(
                    settings_.clock_sync_mode == ClockSyncMode::kDeterministicPlayout);
                test_rx_->audio_matrix().set_atomic_frame_lock(settings_.atomic_frame_lock);
                test_rx_->audio_matrix().set_underrun_prefill(settings_.underrun_prefill,
                                                              uint32_t(settings_.underrun_prefill_pct));
            }
        }

        if (need_grid_restart) {
            restart_grid_node_locked();
        } else {
            std::lock_guard<std::mutex> glk(grid_mu_);
            if (grid_node_) {
                grid_node_->set_vlan_qos({settings_.grid_vlan_enabled, uint16_t(settings_.grid_vlan_id),
                                          uint8_t(settings_.grid_pcp)});
                grid_node_->set_clock_master(settings_.grid_clock_master ||
                                             settings_.clock_sync_mode == ClockSyncMode::kGridL2Master);
                grid_node_->set_audio_format(settings_.codec == AudioCodecMode::kPcm32f
                                                 ? cl::grid::L2AudioFormat::kFloat32
                                                 : cl::grid::L2AudioFormat::kPcm24Packed);
            }
        }

        if (broadcast_control_sync && settings_.control_sync_enabled) {
            broadcast_control_sync_locked();
        }
    }
    if (need_disc_restart) restart_discovery_responder(clean);
    save_state();
}

UiPreferences AudioServerEngine::ui_prefs() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return ui_prefs_;
}

void AudioServerEngine::set_ui_prefs(const UiPreferences& prefs) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        ui_prefs_ = prefs;
        ui_prefs_.zoom_pct = std::clamp(ui_prefs_.zoom_pct, 75.0f, 150.0f);
    }
    save_state();
}

// ---- Native CrossLink Controller Integration ----

void AudioServerEngine::scan_for_controllers_async() {
    {
        std::lock_guard<std::mutex> glk(grid_mu_);
        if (grid_node_) {
            grid_node_->broadcast_discovery_probe();
            grid_node_->announce_self();
        }
    }
    if (disc_busy_.exchange(true, std::memory_order_acq_rel)) return;
    if (disc_thread_.joinable()) disc_thread_.join();
    disc_thread_ = std::thread([this]() {
        uint16_t dport = cl::kAudioDiscoveryPort;
        uint16_t my_rx = 5004;
        std::string pri, sec;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            dport = settings_.discovery_port;
            my_rx = settings_.aoip_rx_port;
            pri = settings_.primary_nic_ip;
            sec = settings_.secondary_nic_ip;
        }
        const auto nodes = cl::audio_discovery_scan(350, dport, pri, sec);
        const std::string my_ip = detect_primary_ipv4();

        std::string auto_ip;
        uint16_t auto_port = 5005;
        std::string auto_name;

        {
            std::lock_guard<std::mutex> lk(state_mu_);
            std::vector<ControllerNodeInfo> updated;
            for (const auto& n : nodes) {
                const uint16_t node_rx = n.aoip_rx_port ? n.aoip_rx_port : n.stream_port;
                const bool same_host = (n.ip == "127.0.0.1" || n.ip == my_ip);
                // Ignore only ourselves (same host + our own rx_port + "CrossLink Server")
                if (same_host && node_rx == my_rx && contains_ci(n.device_name, "CrossLink Server")) {
                    continue;
                }
                ControllerNodeInfo c;
                c.id = n.ip + ":" + std::to_string(node_rx);
                c.name = n.device_name.empty() ? (n.hostname.empty() ? n.ip : n.hostname) : n.device_name;
                c.os = n.os.empty() ? "LAN" : n.os;
                c.ip = n.ip;
                c.rx_port = node_rx;
                c.tx_port = n.aoip_tx_port ? n.aoip_tx_port : cl::kAudioStreamPort;
                c.rtt_ms = n.rtt_ms;
                c.is_l2 = false;
                c.is_controller = contains_ci(c.name, "controller") || contains_ci(n.audio_driver, "controller");
                c.connected = (active_ctrl_linked_ && active_ctrl_ip_ == c.ip && active_ctrl_rx_port_ == c.rx_port);
                if (settings_.auto_connect_controller && !active_ctrl_linked_ && auto_ip.empty() &&
                    (c.is_controller || !same_host)) {
                    auto_ip = c.ip;
                    auto_port = c.rx_port;
                    auto_name = c.name;
                }
                updated.push_back(std::move(c));
            }
            controllers_ = std::move(updated);
        }

        if (!auto_ip.empty()) {
            connect_controller(auto_ip, auto_port, auto_name);
        }
        disc_busy_.store(false, std::memory_order_release);
    });
}

std::vector<ControllerNodeInfo> AudioServerEngine::discovered_controllers() const {
    std::vector<ControllerNodeInfo> out;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        out = controllers_;
        for (auto& c : out) {
            c.connected = (active_ctrl_linked_ && active_ctrl_ip_ == c.ip && active_ctrl_rx_port_ == c.rx_port);
        }
    }
    {
        std::lock_guard<std::mutex> glk(grid_mu_);
        if (grid_node_) {
            for (const auto& gn : grid_node_->discovered_nodes()) {
                ControllerNodeInfo c;
                c.id = gn.mac.to_string();
                c.name = gn.name.empty() ? gn.mac.to_string() : gn.name;
                c.os = "Grid L2";
                c.mac = gn.mac.to_string();
                c.is_l2 = true;
                c.is_controller = (gn.role == cl::grid::GridNodeRole::kStudioHost);
                c.connected = (!grid_controller_mac_.is_zero() && gn.mac == grid_controller_mac_);
                out.push_back(std::move(c));
            }
        }
    }
    return out;
}

bool AudioServerEngine::connect_controller(const std::string& ip, uint16_t rx_port,
                                           const std::string& name) {
    if (ip.empty()) return false;
    const uint16_t port = rx_port ? rx_port : cl::kAudioDuplexListenPort;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        settings_.manual_controller_ip = ip;
        settings_.manual_controller_port = port;
        restart_controller_sender_locked(ip, port, name.empty() ? "CrossLink Controller" : name);
        ok = active_ctrl_linked_;
        if (ok && settings_.control_sync_enabled) {
            broadcast_control_sync_locked();
        }
    }
    if (ok) save_state();
    return ok;
}

void AudioServerEngine::disconnect_controller() {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        settings_.manual_controller_ip.clear();
        active_ctrl_linked_ = false;
        active_ctrl_ip_.clear();
        active_ctrl_name_.clear();
        std::lock_guard<std::mutex> nlk(net_mu_);
        ctrl_sender_.reset();
    }
    save_state();
}

void AudioServerEngine::restart_controller_sender_locked(const std::string& ip, uint16_t rx_port,
                                                         const std::string& name) {
    std::lock_guard<std::mutex> nlk(net_mu_);
    ctrl_sender_.reset();
    active_ctrl_linked_ = false;

    if (ip.empty()) return;
    cl::AudioSenderConfig scfg;
    scfg.dest_ip = ip;
    scfg.dest_port = rx_port ? rx_port : settings_.aoip_tx_port;
    scfg.bind_ip = settings_.primary_nic_ip;
    scfg.secondary_bind_ip = settings_.secondary_nic_ip;
    scfg.mtu = size_t(settings_.mtu);
    scfg.sample_rate = uint32_t(settings_.sample_rate);
    scfg.latency_ms = uint32_t(settings_.buffer_latency_ms);

    auto sender = std::make_unique<cl::AudioSender>(scfg);
    if (!sender->init()) return;
    sender->set_audio_codec_profile(to_crosslink_codec(settings_.codec, settings_.bitrate_kbps_per_ch));
    sender->set_wifi_redundancy(settings_.wifi_redundancy, settings_.wifi_stagger_us);
    sender->set_control_sync_callback([this](const cl::ControlSyncPayload& cs) {
        enqueue_incoming_control_sync(cs);
    });

    ctrl_sender_ = std::move(sender);
    active_ctrl_ip_ = ip;
    active_ctrl_rx_port_ = scfg.dest_port;
    active_ctrl_name_ = name.empty() ? "CrossLink Controller" : name;
    active_ctrl_linked_ = true;
}

void AudioServerEngine::broadcast_control_sync_locked() {
    cl::ControlSyncPayload cs{};
    cs.revision = ++control_sync_rev_;
    cs.origin_id = local_origin_id_;
    cs.audio_channels = uint16_t(
        std::clamp(std::max(2, std::max(mapped_tx_channels_, mapped_rx_channels_)), 2, kMaxBridgeChannels));
    cs.audio_bitrate_kbps = (settings_.codec == AudioCodecMode::kOpusLL ||
                             settings_.codec == AudioCodecMode::kImaAdpcm)
                                ? uint16_t(settings_.bitrate_kbps_per_ch)
                                : 0;
    cs.target_buffer_ms = uint16_t(settings_.buffer_latency_ms);
    cs.latency_mode = settings_.latency_mode == LatencyMode::kAdaptive ? 1 : 0;
    cs.midi_only = 0;
    cs.active_preset_id = -1;
    cs.flags = 0;
    cs.master_gain_cb = 0;
    cs.audio_codec = uint8_t(to_crosslink_codec(settings_.codec, settings_.bitrate_kbps_per_ch));

    std::lock_guard<std::mutex> nlk(net_mu_);
    if (ctrl_sender_) ctrl_sender_->send_control_sync(cs);
    if (aoip_rx_) aoip_rx_->send_control_sync(cs);
}

void AudioServerEngine::enqueue_incoming_control_sync(const cl::ControlSyncPayload& cs) {
    if (cs.origin_id == local_origin_id_) return;
    {
        std::lock_guard<std::mutex> lk(cs_in_mu_);
        pending_cs_ = cs;
    }
    pending_cs_flag_.store(true, std::memory_order_release);
}

void AudioServerEngine::process_pending_control_sync() {
    if (!pending_cs_flag_.exchange(false, std::memory_order_acq_rel)) return;
    cl::ControlSyncPayload cs{};
    {
        std::lock_guard<std::mutex> lk(cs_in_mu_);
        cs = pending_cs_;
    }
    if (cs.origin_id == local_origin_id_) return;
    ServerSettings updated;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (!settings_.control_sync_enabled) return;
        last_ctrl_sync_rev_ = cs.revision;
        updated = settings_;
        if (cs.target_buffer_ms >= 2 && cs.target_buffer_ms <= 2000) {
            updated.buffer_latency_ms = cs.target_buffer_ms;
        }
        updated.latency_mode = cs.latency_mode ? LatencyMode::kAdaptive : LatencyMode::kFixed;
        if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm16)) {
            updated.codec = AudioCodecMode::kPcm16;
        } else if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm24)) {
            updated.codec = AudioCodecMode::kPcm24;
        } else if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm32F)) {
            updated.codec = AudioCodecMode::kPcm32f;
        } else if (cs.audio_bitrate_kbps > 0) {
            updated.codec = AudioCodecMode::kOpusLL;
            updated.bitrate_kbps_per_ch = std::clamp<int>(cs.audio_bitrate_kbps, 64, 256);
        }
    }
    apply_settings(updated, false);
}

// ---- Native Transport Subsystems ----

void AudioServerEngine::restart_aoip_receiver_locked() {
    aoip_rx_stop_.store(true, std::memory_order_release);
    if (aoip_rx_thread_.joinable()) aoip_rx_thread_.join();

    std::lock_guard<std::mutex> nlk(net_mu_);
    aoip_rx_.reset();

    cl::AudioReceiverConfig rcfg;
    rcfg.bind_ip = settings_.primary_nic_ip.empty() ? "0.0.0.0" : settings_.primary_nic_ip;
    rcfg.bind_port = settings_.aoip_rx_port;
    rcfg.sample_rate = uint32_t(settings_.sample_rate);
    rcfg.latency_ms = uint32_t(settings_.buffer_latency_ms);
    rcfg.adaptive_jitter = (settings_.latency_mode == LatencyMode::kAdaptive);

    auto rx = std::make_unique<cl::AudioReceiver>(rcfg);
    if (!rx->init()) {
        rcfg.bind_port = 0;
        rx = std::make_unique<cl::AudioReceiver>(rcfg);
        rx->init();
    }
    rx->set_deterministic_playout(settings_.clock_sync_mode == ClockSyncMode::kDeterministicPlayout);
    rx->audio_matrix().set_atomic_frame_lock(settings_.atomic_frame_lock);
    rx->audio_matrix().set_underrun_prefill(settings_.underrun_prefill,
                                            uint32_t(settings_.underrun_prefill_pct));
    rx->set_control_sync_callback([this](const cl::ControlSyncPayload& cs) {
        enqueue_incoming_control_sync(cs);
    });

    aoip_rx_ = std::move(rx);
    aoip_rx_stop_.store(false, std::memory_order_release);
    aoip_rx_thread_ = std::thread([this]() {
        cl::AudioReceiver* raw = nullptr;
        {
            std::lock_guard<std::mutex> lk(net_mu_);
            raw = aoip_rx_.get();
        }
        if (raw) raw->run(aoip_rx_stop_);
    });
}

void AudioServerEngine::restart_grid_node_locked() {
    std::lock_guard<std::mutex> glk(grid_mu_);
    grid_node_.reset();
    grid_loopback_sw_.reset();
    grid_controller_mac_ = {};

    std::string status;
    grid_native_ok_ = cl::grid::l2_native_backend_available(&status);
    grid_status_msg_ = status;

    if (settings_.transport != TransportMode::kGridL2Ethernet) return;

    std::unique_ptr<cl::grid::L2Transport> tr;
    cl::grid::L2AdapterInfo chosen{};
    bool have_adapter = false;
    if (!settings_.grid_adapter_name.empty()) {
        for (const auto& a : l2_adapters_) {
            if (a.device_name == settings_.grid_adapter_name || a.friendly_name == settings_.grid_adapter_name) {
                chosen = a;
                have_adapter = true;
                break;
            }
        }
    }
    if (!have_adapter) have_adapter = cl::grid::pick_default_l2_adapter(l2_adapters_, chosen);
    if (have_adapter && grid_native_ok_) {
        std::string err;
        tr = cl::grid::create_native_l2_transport(chosen, &err);
        if (!tr) grid_status_msg_ = "L2 fallback (loopback): " + err;
    }
    if (!tr) {
        grid_loopback_sw_ = std::make_shared<cl::grid::L2LoopbackSwitch>();
        cl::grid::MacAddress mac{{{0x02, 0x43, 0x4C, 0x53, 0x00, 0x01}}};
        tr = cl::grid::create_loopback_l2_transport(grid_loopback_sw_, mac);
    }

    cl::grid::GridNodeConfig gcfg;
    gcfg.node_name = "CrossLink Server (" + local_host_name() + ")";
    gcfg.role = cl::grid::GridNodeRole::kStageboxIo;  // Native Stagebox I/O role for CrossLink Controller L2!
    gcfg.max_channels = cl::grid::kGridMaxChannels;
    gcfg.sample_rate = uint32_t(settings_.sample_rate);
    gcfg.audio_fmt = settings_.codec == AudioCodecMode::kPcm32f
                         ? cl::grid::L2AudioFormat::kFloat32
                         : cl::grid::L2AudioFormat::kPcm24Packed;
    gcfg.vlan = {settings_.grid_vlan_enabled, uint16_t(settings_.grid_vlan_id),
                 uint8_t(settings_.grid_pcp)};
    gcfg.clock_master =
        settings_.grid_clock_master || settings_.clock_sync_mode == ClockSyncMode::kGridL2Master;
    gcfg.clock_priority = uint8_t(settings_.grid_clock_priority);
    gcfg.is_backup_dsp = false;

    grid_rx_ring_.configure(kMaxBridgeChannels);
    grid_node_ = std::make_unique<cl::grid::GridNode>(std::move(tr), gcfg);
    grid_node_->set_audio_rx_callback([this](const cl::grid::MacAddress&, uint16_t, uint16_t ch_start,
                                             uint16_t ch_count, uint16_t samples_per_ch, uint32_t,
                                             const float* const* planes, uint8_t) {
        if (!planes || samples_per_ch == 0 || ch_start >= kMaxBridgeChannels) return;
        std::array<const float*, kMaxBridgeChannels> shifted{};
        const uint16_t n = std::min<uint16_t>(ch_count, uint16_t(kMaxBridgeChannels - ch_start));
        for (uint16_t i = 0; i < n; ++i) shifted[ch_start + i] = planes[i];
        grid_rx_ring_.write(shifted.data(), uint32_t(ch_start + n), samples_per_ch);
    });
    grid_node_->broadcast_discovery_probe();
    grid_node_->announce_self();
}

// ---- Diagnostic UDP Loopback Channel Test ----

void AudioServerEngine::toggle_channel_test() {
    if (is_channel_test_active()) stop_channel_test();
    else start_channel_test();
}

void AudioServerEngine::start_channel_test() {
    if (test_active_.exchange(true, std::memory_order_acq_rel)) return;
    test_stop_.store(false, std::memory_order_release);
    if (test_thread_.joinable()) test_thread_.join();
    test_thread_ = std::thread([this]() { channel_test_loop(); });
}

void AudioServerEngine::stop_channel_test() {
    test_stop_.store(true, std::memory_order_release);
    if (test_thread_.joinable()) test_thread_.join();
    {
        std::lock_guard<std::mutex> lk(test_mu_);
        test_tx_.reset();
        test_rx_.reset();
    }
    test_active_.store(false, std::memory_order_release);
}

void AudioServerEngine::channel_test_loop() {
    const ServerSettings cur = settings();
    const uint32_t sr = uint32_t(cur.sample_rate);
    const int n_ch = 8;

    cl::AudioReceiverConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.sample_rate = sr;
    rcfg.latency_ms = uint32_t(cur.buffer_latency_ms);
    rcfg.adaptive_jitter = (cur.latency_mode == LatencyMode::kAdaptive);
    rcfg.ping_interval_us = 100000;

    auto rx = std::make_unique<cl::AudioReceiver>(rcfg);
    if (!rx->init()) {
        test_active_.store(false, std::memory_order_release);
        return;
    }
    rx->set_deterministic_playout(cur.clock_sync_mode == ClockSyncMode::kDeterministicPlayout);
    rx->audio_matrix().set_atomic_frame_lock(cur.atomic_frame_lock);
    rx->audio_matrix().set_underrun_prefill(cur.underrun_prefill, uint32_t(cur.underrun_prefill_pct));

    cl::AudioSenderConfig scfg;
    scfg.dest_ip = "127.0.0.1";
    scfg.dest_port = rx->local_port();
    scfg.sample_rate = sr;
    scfg.latency_ms = uint32_t(cur.buffer_latency_ms);
    scfg.mtu = size_t(cur.mtu);

    auto tx = std::make_unique<cl::AudioSender>(scfg);
    if (!tx->init()) {
        test_active_.store(false, std::memory_order_release);
        return;
    }
    tx->set_audio_codec_profile(to_crosslink_codec(cur.codec, cur.bitrate_kbps_per_ch));
    tx->set_wifi_redundancy(cur.wifi_redundancy, cur.wifi_stagger_us);

    {
        std::lock_guard<std::mutex> lk(test_mu_);
        test_tx_ = std::move(tx);
        test_rx_ = std::move(rx);
    }

    std::atomic<bool> rx_stop{false};
    std::thread rx_thr([this, &rx_stop]() {
        cl::AudioReceiver* raw_rx = nullptr;
        {
            std::lock_guard<std::mutex> lk(test_mu_);
            raw_rx = test_rx_.get();
        }
        if (raw_rx) raw_rx->run(rx_stop);
    });

    constexpr uint32_t kBlockFrames = 240;
    const uint64_t period_us = uint64_t(kBlockFrames) * 1000000ull / sr;
    cl::RealtimeThreadScope rt_scope{static_cast<uint32_t>(period_us)};

    std::vector<std::vector<float>> tx_planes(static_cast<size_t>(n_ch),
                                              std::vector<float>(kBlockFrames, 0.0f));
    std::vector<std::vector<float>> rx_planes(static_cast<size_t>(n_ch),
                                              std::vector<float>(kBlockFrames, 0.0f));
    std::vector<float*> rx_ptrs(static_cast<size_t>(n_ch), nullptr);
    for (int c = 0; c < n_ch; ++c) rx_ptrs[size_t(c)] = rx_planes[size_t(c)].data();

    std::vector<double> phases(static_cast<size_t>(n_ch), 0.0);
    uint64_t next_tick = cl::now_us() + period_us;

    while (!test_stop_.load(std::memory_order_acquire)) {
        cl::sleep_until_us(next_tick, [] {});
        const uint64_t now = cl::now_us();
        next_tick += period_us;
        if (next_tick + period_us * 4 < now) next_tick = now + period_us;

        {
            std::lock_guard<std::mutex> lk(test_mu_);
            if (test_tx_) {
                for (int c = 0; c < n_ch; ++c) {
                    const double freq = 220.0 * std::pow(2.0, double(c) / 12.0);
                    const double inc = kTwoPi * freq / double(sr);
                    double ph = phases[size_t(c)];
                    float* dst = tx_planes[size_t(c)].data();
                    for (uint32_t i = 0; i < kBlockFrames; ++i) {
                        dst[i] = 0.25f * float(std::sin(ph));
                        ph += inc;
                        if (ph >= kTwoPi) ph -= kTwoPi;
                    }
                    phases[size_t(c)] = ph;
                    test_tx_->push_audio_channel(uint16_t(c), dst, kBlockFrames, cl::AudioFormat2::kFloat32);
                }
                test_tx_->service_control();
            }
            if (test_rx_) {
                test_rx_->pop_audio_multichannel_planar(rx_ptrs.data(), uint32_t(n_ch), kBlockFrames);
            }
        }
    }

    rx_stop.store(true, std::memory_order_release);
    if (rx_thr.joinable()) rx_thr.join();
    test_active_.store(false, std::memory_order_release);
}

// ---- Main Background Service Loop (Auto-Link Incoming Controller + Grid Poll + Telemetry) ----

void AudioServerEngine::server_loop() {
    prev_tel_us_ = cl::now_us();
    uint64_t last_grid_poll_us = prev_tel_us_;
    uint64_t last_grid_ann_us = prev_tel_us_;

    while (!stop_req_.load(std::memory_order_acquire)) {
        const uint64_t now = cl::now_us();

        process_pending_control_sync();

        // 1. Service control packets & auto-detect incoming CrossLink Controller endpoint
        std::string incoming_ctrl_ip;
        {
            std::lock_guard<std::mutex> nlk(net_mu_);
            if (ctrl_sender_) ctrl_sender_->service_control_try();
            if (aoip_rx_) {
                cl::Endpoint ep{};
                if (aoip_rx_->sender_endpoint(ep)) {
                    const std::string ep_str = ep.to_string();
                    const auto colon = ep_str.find(':');
                    const std::string ip = (colon == std::string::npos) ? ep_str : ep_str.substr(0, colon);
                    if (!ip.empty() && ip != "0.0.0.0") incoming_ctrl_ip = ip;
                }
            }
        }
        if (!incoming_ctrl_ip.empty()) {
            bool should_bind = false;
            uint16_t tx_port = 5005;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                if (settings_.auto_connect_controller &&
                    (!active_ctrl_linked_ || active_ctrl_ip_ != incoming_ctrl_ip)) {
                    should_bind = true;
                    tx_port = settings_.aoip_tx_port;
                }
            }
            if (should_bind) {
                std::lock_guard<std::mutex> lk(state_mu_);
                restart_controller_sender_locked(incoming_ctrl_ip, tx_port, "CrossLink Controller (Auto)");
                if (active_ctrl_linked_ && settings_.control_sync_enabled) {
                    broadcast_control_sync_locked();
                }
            }
        }

        // 2. Poll CrossLink Grid L2 (Discovery, Clock Sync, Decentralized P2P Route Rules from Controller)
        if (now - last_grid_poll_us >= 10000) {
            last_grid_poll_us = now;
            std::lock_guard<std::mutex> glk(grid_mu_);
            if (grid_node_) {
                grid_node_->poll(128);
                if (grid_node_->config().clock_master) {
                    grid_node_->emit_clock_sync(matrix_.frames_mixed());
                }
                if (now - last_grid_ann_us >= 2000000) {
                    last_grid_ann_us = now;
                    grid_node_->announce_self();
                }
                if (grid_controller_mac_.is_zero()) {
                    for (const auto& gn : grid_node_->discovered_nodes()) {
                        if (gn.role == cl::grid::GridNodeRole::kStudioHost) {
                            grid_controller_mac_ = gn.mac;
                            break;
                        }
                    }
                }
            }
        }

        // 3. Telemetry sampling (10 Hz)
        if (now - prev_tel_us_ >= 100000) {
            sample_telemetry(now);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void AudioServerEngine::sample_telemetry(uint64_t now_us) {
    const double dt_s = std::max(0.01, double(now_us - prev_tel_us_) * 1e-6);
    prev_tel_us_ = now_us;

    ServerSettings s;
    int active_devs = 0, tx_ch = 0, rx_ch = 0;
    bool ctrl_linked = false;
    std::string ctrl_ip, ctrl_name;
    uint16_t ctrl_port = 5005;
    uint64_t last_rev = 0;
    uint64_t phys_xruns = 0;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        s = settings_;
        tx_ch = mapped_tx_channels_;
        rx_ch = mapped_rx_channels_;
        ctrl_linked = active_ctrl_linked_;
        ctrl_ip = active_ctrl_ip_;
        ctrl_port = active_ctrl_rx_port_;
        ctrl_name = active_ctrl_name_;
        last_rev = last_ctrl_sync_rev_;
        for (const auto& d : phys_devices_) {
            if (d.enabled && d.matrix_slot_id >= 1) {
                ++active_devs;
                phys_xruns += matrix_.slot_status(d.matrix_slot_id).xruns;
            }
        }
    }

    uint64_t tx_bytes = 0, rx_bytes = 0, tx_pkts = 0, rx_pkts = 0;
    uint64_t lost_total = 0, rec_total = 0, xruns_total = phys_xruns;
    uint64_t cs_tx = 0, cs_rx = 0, failover_pkts = 0;
    bool dual_nic = false;
    double eff_lat_ms = double(s.buffer_latency_ms);
    double rtt_ms = 0.0, jitter_ms = 0.0;
    bool clk_synced = false;
    double clk_sigma_us = 0.0, clk_skew_ppm = 0.0;
    bool have_live_stream = false;

    {
        std::lock_guard<std::mutex> tlk(test_mu_);
        if (test_tx_) {
            const auto st = test_tx_->stats();
            tx_bytes += st.audio_bytes_sent;
            tx_pkts += st.audio_packets_sent + st.fec_packets_sent + st.retransmits_sent;
            cs_tx += st.control_sync_tx;
            cs_rx += st.control_sync_rx;
            have_live_stream = true;
        }
        if (test_rx_) {
            rx_bytes += test_rx_->audio_bytes_rx();
            rx_pkts += test_rx_->audio_packets_rx();
            const double el = test_rx_->effective_latency_ms();
            if (el > 0.05) eff_lat_ms = el;
            const auto& mc = test_rx_->master_clock();
            clk_synced = mc.synced();
            rtt_ms = double(mc.last_rtt_us()) * 0.001;
            clk_sigma_us = std::min(9999.0, mc.offset_sigma_us());
            clk_skew_ppm = mc.skew_ppm();
            uint32_t max_jit_us = 0;
            for (uint16_t c = 0; c < 8; ++c) {
                const auto cst = test_rx_->audio_channel_rx_stats(c);
                lost_total += cst.packets_lost;
                rec_total += cst.fec_recovered + cst.nack_recovered;
                max_jit_us = std::max(max_jit_us, cst.jitter_us);
            }
            jitter_ms = double(max_jit_us) * 0.001;
            xruns_total += test_rx_->audio_matrix().total_underruns();
        }
    }

    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        if (ctrl_sender_) {
            const auto st = ctrl_sender_->stats();
            tx_bytes += st.audio_bytes_sent;
            tx_pkts += st.audio_packets_sent + st.fec_packets_sent + st.retransmits_sent;
            cs_tx += st.control_sync_tx;
            cs_rx += st.control_sync_rx;
            failover_pkts += st.failover_packets;
            dual_nic = ctrl_sender_->dual_nic_active();
        }
        if (aoip_rx_) {
            rx_bytes += aoip_rx_->audio_bytes_rx();
            rx_pkts += aoip_rx_->audio_packets_rx();
            cs_tx += aoip_rx_->control_sync_tx_count();
            cs_rx += aoip_rx_->control_sync_rx_count();
            if (!have_live_stream && aoip_rx_->audio_packets_rx() > 0) {
                const double el = aoip_rx_->effective_latency_ms();
                if (el > 0.05) eff_lat_ms = el;
                const auto& mc = aoip_rx_->master_clock();
                clk_synced = mc.synced();
                rtt_ms = double(mc.last_rtt_us()) * 0.001;
                clk_sigma_us = std::min(9999.0, mc.offset_sigma_us());
                clk_skew_ppm = mc.skew_ppm();
                uint32_t max_jit_us = 0;
                for (uint16_t c = 0; c < uint16_t(kMaxBridgeChannels); ++c) {
                    const auto cst = aoip_rx_->audio_channel_rx_stats(c);
                    lost_total += cst.packets_lost;
                    rec_total += cst.fec_recovered + cst.nack_recovered;
                    max_jit_us = std::max(max_jit_us, cst.jitter_us);
                }
                jitter_ms = double(max_jit_us) * 0.001;
                xruns_total += aoip_rx_->audio_matrix().total_underruns();
            }
        }
    }

    bool grid_ok = false;
    std::string grid_msg, grid_mac;
    int grid_routes = 0;
    uint64_t grid_tx = 0, grid_rx = 0;
    bool grid_ctrl_ok = false;
    std::string grid_ctrl_mac_str;
    {
        std::lock_guard<std::mutex> glk(grid_mu_);
        grid_ok = grid_native_ok_;
        grid_msg = grid_status_msg_;
        if (grid_node_) {
            grid_mac = grid_node_->mac().to_string();
            grid_routes = int(grid_node_->active_tx_routes().size());
            grid_tx = grid_node_->audio_tx_frames();
            grid_rx = grid_node_->audio_rx_frames();
            if (!grid_controller_mac_.is_zero()) {
                grid_ctrl_ok = true;
                grid_ctrl_mac_str = grid_controller_mac_.to_string();
            }
            if (s.transport == TransportMode::kGridL2Ethernet) {
                const auto gcs = grid_node_->clock_status();
                clk_synced = gcs.is_master || gcs.locked;
                clk_skew_ppm = gcs.drift_ppm;
            }
        }
    }

    const uint64_t d_tx = (tx_bytes >= prev_tx_bytes_) ? (tx_bytes - prev_tx_bytes_) : tx_bytes;
    const uint64_t d_rx = (rx_bytes >= prev_rx_bytes_) ? (rx_bytes - prev_rx_bytes_) : rx_bytes;
    const uint64_t total_pkts_now = tx_pkts + rx_pkts;
    const uint64_t d_pkts = (total_pkts_now >= prev_pkts_) ? (total_pkts_now - prev_pkts_) : total_pkts_now;
    prev_tx_bytes_ = tx_bytes;
    prev_rx_bytes_ = rx_bytes;
    prev_pkts_ = total_pkts_now;

    const double tx_mbps = (double(d_tx) * 8.0) / (dt_s * 1e6);
    const double rx_mbps = (double(d_rx) * 8.0) / (dt_s * 1e6);
    const double tot_mbps = tx_mbps + rx_mbps;
    const uint64_t pps = uint64_t(double(d_pkts) / dt_s);

    std::lock_guard<std::mutex> tlk(tel_mu_);
    tel_.server_running = running_.load(std::memory_order_acquire);
    tel_.sample_rate = s.sample_rate;
    tel_.active_physical_devices = active_devs;
    tel_.mapped_tx_channels = tx_ch;
    tel_.mapped_rx_channels = rx_ch;
    tel_.adaptive_mode = (s.latency_mode == LatencyMode::kAdaptive);
    tel_.codec_short_label = codec_display_name(s.codec);
    tel_.simd_info = cl_get_cpu_simd_info();

    if (s.transport == TransportMode::kGridL2Ethernet) {
        tel_.transport_short = "Grid L2 (0x88B6)";
        tel_.transport_badge = "Grid L2 0x88B6 · Stagebox I/O";
        tel_.controller_connected = grid_ctrl_ok;
        tel_.controller_name = grid_ctrl_ok ? "CrossLink Controller L2" : "";
        tel_.controller_endpoint = grid_ctrl_ok ? (grid_ctrl_mac_str + " (L2)") : "";
        tel_.controller_sync_status =
            grid_ctrl_ok ? ("Синхронізовано по Layer-2 · MAC " + grid_ctrl_mac_str)
                         : "Очікування L2 Discovery від CrossLink Controller (0x88B6)...";
        tel_.clock_status_line = std::string(clk_synced ? "L2 Lock · " : "L2 Ready · ") +
                                 (s.grid_clock_master ? "Master" : "Slave") + " · " +
                                 std::to_string(s.sample_rate / 1000) + " kHz";
    } else {
        tel_.transport_short = "CLAP v1 (UDP)";
        tel_.transport_badge = "CLAP v1 · RX " + std::to_string(s.aoip_rx_port) + " / TX " +
                               std::to_string(s.aoip_tx_port);
        tel_.controller_connected = ctrl_linked;
        tel_.controller_name = ctrl_name;
        tel_.controller_endpoint =
            ctrl_linked ? (ctrl_ip + ":" + std::to_string(ctrl_port)) : "";
        if (ctrl_linked) {
            tel_.controller_sync_status = "Підключено до " + ctrl_name + " (" + ctrl_ip + ":" +
                                          std::to_string(ctrl_port) + ")";
        } else {
            tel_.controller_sync_status =
                "Очікування CrossLink Controller (UDP Discovery " + std::to_string(s.discovery_port) +
                " / вхідний RX " + std::to_string(s.aoip_rx_port) + ")";
        }
        char cbuf[128];
        if (clk_synced) {
            std::snprintf(cbuf, sizeof(cbuf), "Kalman Lock · %.1f ppm · %d kHz", clk_skew_ppm,
                          s.sample_rate / 1000);
        } else {
            std::snprintf(cbuf, sizeof(cbuf), "MasterClock Ready · %d kHz", s.sample_rate / 1000);
        }
        tel_.clock_status_line = cbuf;
    }

    tel_.tx_mbps = tx_mbps;
    tel_.rx_mbps = rx_mbps;
    tel_.total_mbps = tot_mbps;
    tel_.packets_per_sec = pps;
    tel_.effective_latency_ms = eff_lat_ms;
    tel_.rtt_ms = rtt_ms;
    tel_.jitter_ms = jitter_ms;

    const uint64_t disp_lost = (lost_total >= counter_base_lost_) ? (lost_total - counter_base_lost_) : 0;
    const uint64_t disp_rec = (rec_total >= counter_base_rec_) ? (rec_total - counter_base_rec_) : 0;
    const uint64_t disp_tot =
        (total_pkts_now >= counter_base_total_) ? (total_pkts_now - counter_base_total_) : 0;
    const uint64_t disp_xruns =
        (xruns_total >= counter_base_xruns_) ? (xruns_total - counter_base_xruns_) : 0;

    tel_.packets_total = disp_tot;
    tel_.packets_lost = disp_lost;
    tel_.packets_recovered = disp_rec;
    tel_.xruns = disp_xruns;
    tel_.loss_pct = (disp_tot + disp_lost > 0)
                        ? (100.0 * double(disp_lost) / double(disp_tot + disp_lost))
                        : 0.0;

    tel_.clock_synced = clk_synced;
    tel_.clock_sigma_us = clk_synced ? std::max(1.0, clk_sigma_us) : 0.0;
    tel_.clock_skew_ppm = clk_skew_ppm;

    tel_.control_sync_tx = cs_tx;
    tel_.control_sync_rx = cs_rx;
    tel_.last_control_sync_rev = last_rev;
    tel_.dual_nic_active = dual_nic;
    tel_.dual_nic_failover_pkts = failover_pkts;
    tel_.grid_native_available = grid_ok;
    tel_.grid_status_text = std::move(grid_msg);
    tel_.grid_local_mac = std::move(grid_mac);
    tel_.grid_active_routes = grid_routes;
    tel_.grid_tx_frames = grid_tx;
    tel_.grid_rx_frames = grid_rx;
    tel_.channel_test_active = test_active_.load(std::memory_order_acquire);
}

TelemetrySnapshot AudioServerEngine::telemetry() const {
    std::lock_guard<std::mutex> lk(tel_mu_);
    return tel_;
}

void AudioServerEngine::reset_telemetry_counters() {
    std::lock_guard<std::mutex> lk(tel_mu_);
    counter_base_lost_ += tel_.packets_lost;
    counter_base_rec_ += tel_.packets_recovered;
    counter_base_total_ += tel_.packets_total;
    counter_base_xruns_ += tel_.xruns;
    tel_.packets_lost = 0;
    tel_.packets_recovered = 0;
    tel_.packets_total = 0;
    tel_.xruns = 0;
    tel_.loss_pct = 0.0;
}

bool AudioServerEngine::save_state() {
    PersistedState st;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        st.settings = settings_;
        st.ui = ui_prefs_;
        st.has_saved_device_selection = has_saved_device_selection_;
        for (const auto& uid : enabled_uids_) st.enabled_device_uids.push_back(uid);
    }
    return save_persisted_state(state_path_, st);
}

}  // namespace cls
