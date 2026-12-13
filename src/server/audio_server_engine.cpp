#include "server/audio_server_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <set>

#include "common/clock.hpp"
#include "common/cpu_features.hpp"
#include "common/rt_thread.hpp"
#include "crosslink/crosslink_sdk.h"
#include "platform/app_paths.hpp"

namespace cls {

namespace {

constexpr double kTwoPi = 6.28318530717958647692;

float linear_to_dbfs(float peak) {
    if (peak <= 1e-6f) return -120.0f;
    return std::clamp(20.0f * std::log10(peak), -120.0f, 6.0f);
}

std::string format_local_time_hhmmss() {
    const std::time_t t = std::time(nullptr);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return buf;
}

DeviceIconKind guess_audio_icon(const std::string& name, int in_ch, int out_ch) {
    std::string low = name;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    if (low.find("headphone") != std::string::npos || low.find("навушн") != std::string::npos ||
        low.find("airpod") != std::string::npos || low.find("speaker") != std::string::npos) {
        return DeviceIconKind::kHeadphones;
    }
    if (low.find("mic") != std::string::npos || low.find("мікроф") != std::string::npos ||
        (in_ch > 0 && out_ch == 0)) {
        return DeviceIconKind::kMicrophone;
    }
    if (low.find("virtual") != std::string::npos || low.find("blackhole") != std::string::npos ||
        low.find("vb-cable") != std::string::npos || low.find("loopback") != std::string::npos) {
        return DeviceIconKind::kVirtualBus;
    }
    return DeviceIconKind::kAudioInterface;
}

std::string make_ch_route_key(const std::string& src_dev_id, int src_ch, int dst_ch) {
    return src_dev_id + ":" + std::to_string(src_ch) + ">" + std::to_string(dst_ch);
}

bool parse_ch_route_key(const std::string& key, std::string& src_dev_id, int& src_ch, int& dst_ch) {
    const size_t colon = key.find(':');
    const size_t arrow = key.find('>', colon == std::string::npos ? 0 : colon + 1);
    if (colon == std::string::npos || arrow == std::string::npos) return false;
    src_dev_id = key.substr(0, colon);
    try {
        src_ch = std::stoi(key.substr(colon + 1, arrow - colon - 1));
        dst_ch = std::stoi(key.substr(arrow + 1));
    } catch (...) {
        return false;
    }
    return true;
}

}  // namespace

cl::AudioCodecProfile AudioServerEngine::to_crosslink_codec(AudioFormatMode mode, int bitrate_kbps) {
    switch (mode) {
        case AudioFormatMode::kPcm16: return cl::AudioCodecProfile::kPcm16;
        case AudioFormatMode::kPcm24:
        case AudioFormatMode::kFlac24: return cl::AudioCodecProfile::kPcm24;
        case AudioFormatMode::kPcm32f: return cl::AudioCodecProfile::kPcm32F;
        case AudioFormatMode::kOpusLL:
        case AudioFormatMode::kImaAdpcm:
            return cl::audio_codec_profile_from_bitrate(std::clamp(bitrate_kbps, 64, 256));
    }
    return cl::AudioCodecProfile::kPcm24;
}

int AudioServerEngine::to_native_sample_rate(int requested_hz) {
    return (requested_hz >= 88200) ? 96000 : 48000;
}

double AudioServerEngine::estimate_bandwidth_mbps(const ProtocolSettings& s) {
    if (s.stream_type == StreamTypeMode::kMidiOnly) return 0.08;
    const int ch = std::max(1, s.stream_channels);
    const double sr = double(s.sample_rate > 0 ? s.sample_rate : 48000);
    double kbps_per_ch = 0.0;
    switch (s.audio_format) {
        case AudioFormatMode::kPcm16: kbps_per_ch = (sr * 16.0) / 1000.0; break;
        case AudioFormatMode::kPcm24: kbps_per_ch = (sr * 24.0) / 1000.0; break;
        case AudioFormatMode::kPcm32f: kbps_per_ch = (sr * 32.0) / 1000.0; break;
        case AudioFormatMode::kFlac24: kbps_per_ch = (sr * 24.0 * 0.56) / 1000.0; break;
        case AudioFormatMode::kOpusLL:
        case AudioFormatMode::kImaAdpcm:
            kbps_per_ch = double(std::clamp(s.bitrate_kbps_per_ch, 64, 320));
            break;
    }
    double mbps = (kbps_per_ch * double(ch)) / 1000.0;
    if (s.fec_and_wifi_redundancy && s.transport == TransportProtocol::kClapV1Udp) {
        mbps *= 1.25;
    }
    return mbps;
}

std::string AudioServerEngine::codec_display_name(AudioFormatMode mode) {
    switch (mode) {
        case AudioFormatMode::kPcm16: return "PCM 16";
        case AudioFormatMode::kPcm24: return "PCM 24";
        case AudioFormatMode::kPcm32f: return "PCM 32f";
        case AudioFormatMode::kFlac24: return "FLAC 24";
        case AudioFormatMode::kOpusLL: return "Opus LL";
        case AudioFormatMode::kImaAdpcm: return "IMA-ADPCM";
    }
    return "PCM 24";
}

std::string AudioServerEngine::codec_subtitle(AudioFormatMode mode, int bitrate_kbps, int sample_rate) {
    switch (mode) {
        case AudioFormatMode::kPcm16: return "PCM 16-bit · Без втрат · компактний CD-формат (-50%)";
        case AudioFormatMode::kPcm24: return "PCM 24-bit · Без втрат · студійний формат (-25%)";
        case AudioFormatMode::kPcm32f: return "PCM 32-bit Float · Майстеринг / точність DAW (Lossless)";
        case AudioFormatMode::kFlac24:
            return "FLAC 24-bit · Без втрат (~44% економії) · заплановано (ядро: PCM 24)";
        case AudioFormatMode::kOpusLL:
            if (sample_rate <= 48000) {
                char buf[128];
                std::snprintf(buf, sizeof(buf), "Opus CELT 2.5 мс · Fullband 20 Гц–20 кГц · %d кбіт/с/кан.",
                              bitrate_kbps);
                return buf;
            }
            return "Opus LL (на 96+ кГц авто-перехід у IMA-ADPCM)";
        case AudioFormatMode::kImaAdpcm: {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "IMA-ADPCM 4/5-біт · Ультранизьке CPU · %d кбіт/с/кан.",
                          bitrate_kbps);
            return buf;
        }
    }
    return {};
}

std::string AudioServerEngine::transport_display_name(TransportProtocol p) {
    switch (p) {
        case TransportProtocol::kClapV1Udp: return "CLAP v1 (UDP + MasterClock)";
        case TransportProtocol::kGridL2Ethernet: return "CrossLink Grid (L2 0x88B6)";
        case TransportProtocol::kPersonalMonitorBus: return "Personal Monitor Bus (5020)";
        case TransportProtocol::kAes67: return "AES67 / RTP + PTPv2 (План)";
        case TransportProtocol::kSrtArq: return "SRT / ARQ WAN/Wi-Fi (План)";
        case TransportProtocol::kWebRtc: return "WebRTC ICE / DTLS-SRTP (План)";
        case TransportProtocol::kThunderboltDirect: return "Thunderbolt / USB Direct (План)";
    }
    return "CLAP v1 (UDP)";
}

std::string AudioServerEngine::transport_short_name(TransportProtocol p) {
    switch (p) {
        case TransportProtocol::kClapV1Udp: return "CLAP v1 (UDP)";
        case TransportProtocol::kGridL2Ethernet: return "Grid L2 (0x88B6)";
        case TransportProtocol::kPersonalMonitorBus: return "Monitor Bus (IP)";
        case TransportProtocol::kAes67: return "AES67 (План)";
        case TransportProtocol::kSrtArq: return "SRT + ARQ (План)";
        case TransportProtocol::kWebRtc: return "WebRTC (План)";
        case TransportProtocol::kThunderboltDirect: return "TB / USB (Без IP)";
    }
    return "CLAP v1 (UDP)";
}

std::string AudioServerEngine::transport_subtitle(TransportProtocol p) {
    switch (p) {
        case TransportProtocol::kClapV1Udp:
            return "Нативний UDP AoIP · CRC32C · DSCP 46 EF · MasterClock Kalman";
        case TransportProtocol::kGridL2Ethernet:
            return "Нативний Raw Ethernet 0x88B6 · 802.1Q/802.1p PCP=6 · 256 кан. + DSP (Без IP)";
        case TransportProtocol::kPersonalMonitorBus:
            return "Нативний UDP 5020 · до 8 IEM-клієнтів · 64→Stereo DSP · 16ch Flow";
        case TransportProtocol::kAes67:
            return "Заплановано · UDP Multicast / RTP · IEEE 1588 PTPv2 (ядро: CLAP v1)";
        case TransportProtocol::kSrtArq:
            return "Заплановано · SRT ARQ Retransmit · AES-128 DTLS (ядро: CLAP v1)";
        case TransportProtocol::kWebRtc:
            return "Заплановано · ICE / DTLS-SRTP · NAT Traversal (ядро: CLAP v1)";
        case TransportProtocol::kThunderboltDirect:
            return "Заплановано · DMA Isochronous P2P Bridge · Без IP і порта";
    }
    return {};
}

std::string AudioServerEngine::clock_mode_display_name(ClockSyncMode m) {
    switch (m) {
        case ClockSyncMode::kMasterClockKalman: return "MasterClock Kalman (Авто)";
        case ClockSyncMode::kDeterministicPlayout: return "Детермінований Playout (±ppm)";
        case ClockSyncMode::kOneWayClock: return "One-Way Clock (Monitor)";
        case ClockSyncMode::kGridL2Master: return "Grid L2 Master (1 мс)";
        case ClockSyncMode::kGridL2Slave: return "Grid L2 Slave";
        case ClockSyncMode::kPtpv2Master: return "PTPv2 Master (IEEE 1588 · План)";
        case ClockSyncMode::kLocalWordClock: return "Локальний Word Clock (План)";
        case ClockSyncMode::kAdaptivePll: return "Адаптивний PLL по потоку (План)";
    }
    return "MasterClock Kalman";
}

std::string AudioServerEngine::reliability_ladder_desc(int latency_ms) {
    if (latency_ms <= 10) return "Ultra-Low (0.5–1 мс чанки · XOR FEC 1+1 / 2+1)";
    if (latency_ms <= 100) return "Balanced / Live (2.5–5 мс чанки · XOR FEC 4+1 + NACK)";
    return "High-Reliability (10–20 мс · інтерлівінг FEC + NACK + дублі)";
}

AudioServerEngine::AudioServerEngine(std::filesystem::path state_path)
    : state_path_(state_path.empty() ? get_default_state_path() : std::move(state_path)) {
    cl_init();
    static std::atomic<uint32_t> s_origin_seq{1};
    local_origin_id_ =
        uint32_t(cl::now_us() & 0xFFFFFFFFu) ^ (s_origin_seq.fetch_add(1, std::memory_order_relaxed) * 2654435761u);
    if (local_origin_id_ == 0) local_origin_id_ = 0x434C5301u;

    tel_.ch_peak_l.fill(-120.0f);
    tel_.ch_peak_r.fill(-120.0f);
    tel_.ch_active.fill(false);

    static const char* kDefaultNames[8] = {
        "Вокал", "Барабани", "Бас", "Клавіші", "Гітара", "Синт", "Мікрофон", "Клік"};
    mixer_channels_.resize(kMaxServerChannels);
    for (int i = 0; i < kMaxServerChannels; ++i) {
        mixer_channels_[size_t(i)].name = (i < 8) ? kDefaultNames[i] : ("Канал " + std::to_string(i + 1));
    }
    sync_all_rt_atomics_locked();

    latency_presets_ = {
        {"preset_live", "Live / In-Ear", 4, LatencyMode::kFixed, false},
        {"preset_studio", "Студія (LAN)", 12, LatencyMode::kAdaptive, false},
        {"preset_wifi", "Wi-Fi Стабільний", 28, LatencyMode::kAdaptive, true},
    };
}

AudioServerEngine::~AudioServerEngine() {
    stop();
    cl_shutdown();
}

std::string AudioServerEngine::gen_id(const std::string& prefix) {
    const uint64_t n = id_counter_.fetch_add(1, std::memory_order_relaxed);
    return prefix + "_" + std::to_string(n);
}

int AudioServerEngine::next_wire_color_locked() const {
    std::set<int> used;
    for (const auto& r : routes_) used.insert(r.color_index % kWirePaletteCount);
    for (int i = 0; i < kWirePaletteCount; ++i) {
        if (!used.count(i)) return i;
    }
    return int(routes_.size() % kWirePaletteCount);
}

void AudioServerEngine::init_default_topology_locked() {
    hosts_.clear();

    HostNode local;
    local.id = "host_local";
    local.name = cl::local_device_name();
    if (local.name.empty()) local.name = "CrossLink Controller";
    local.is_local = true;
    local.is_nva_hub = false;
    local.os = cl::local_os_name();
    local.ip = detect_primary_ipv4();
    local.rx_port = settings_.aoip_rx_port;
    local.tx_port = settings_.aoip_tx_port;
    local.online = true;
    local.enabled = true;
    local.expanded = true;
    local.canvas_x = 36.0f;
    local.canvas_y = 32.0f;

    for (size_t i = 0; i < os_audio_.size(); ++i) {
        const auto& dev = os_audio_[i];
        DeviceItem item;
        item.id = "os_audio_" + std::to_string(i);
        item.name = dev.name;
        item.is_midi = false;
        item.category = DeviceCategory::kLocalPhysical;
        item.icon = guess_audio_icon(dev.name, dev.input_channels, dev.output_channels);
        item.input_channels = dev.input_channels;
        item.output_channels = dev.output_channels;
        item.channels = std::max(1, std::max(dev.input_channels, dev.output_channels));
        item.sample_rate = dev.sample_rate;
        item.can_resample = true;
        item.supported_rates = {44100, 48000, 88200, 96000};
        item.enabled = true;
        item.os_uid = dev.uid;
        item.backend_tag = dev.backend;
        if (item.channels == 2) item.channel_labels = {"Лівий L", "Правий R"};
        local.devices.push_back(std::move(item));
    }

    {
        DeviceItem shm;
        shm.id = "sys_shm_daw_bus";
        shm.name = "DAW Virtual Bus (CrossLink SHM)";
        shm.is_midi = false;
        shm.category = DeviceCategory::kLocalSystem;
        shm.icon = DeviceIconKind::kVirtualBus;
        shm.channels = 64;
        shm.input_channels = 64;
        shm.output_channels = 64;
        shm.sample_rate = uint32_t(to_native_sample_rate(settings_.sample_rate));
        shm.can_resample = true;
        shm.supported_rates = {44100, 48000, 96000};
        shm.enabled = true;
        shm.backend_tag = "SHM 64ch";
        shm.matrix_slot_id = 0;
        local.devices.push_back(std::move(shm));
    }

    for (size_t i = 0; i < os_midi_.size(); ++i) {
        const auto& m = os_midi_[i];
        DeviceItem item;
        item.id = "os_midi_" + std::to_string(i);
        item.name = m.name;
        item.is_midi = true;
        item.category = m.is_virtual ? DeviceCategory::kLocalSystem : DeviceCategory::kLocalPhysical;
        item.icon = m.is_virtual ? DeviceIconKind::kMidiBus : DeviceIconKind::kMidiKeyboard;
        item.channels = 16;
        item.enabled = true;
        item.backend_tag = "MIDI";
        local.devices.push_back(std::move(item));
    }

    {
        DeviceItem vmidi;
        vmidi.id = "sys_crosslink_midi";
        vmidi.name = "CrossLink MIDI (DAW)";
        vmidi.is_midi = true;
        vmidi.category = DeviceCategory::kLocalSystem;
        vmidi.icon = DeviceIconKind::kMidiBus;
        vmidi.channels = 16;
        vmidi.enabled = true;
        vmidi.backend_tag = "MIDI2";
        local.devices.push_back(std::move(vmidi));
    }

    hosts_.push_back(std::move(local));

    // Default NVA Hub ready for immediate routing
    HostNode hub;
    hub.id = "hub_default";
    hub.name = "NVA Hub";
    hub.is_local = false;
    hub.is_nva_hub = true;
    hub.custom_icon = "hub";
    hub.os = "Віртуальний мережевий аудіо хаб";
    hub.ip = detect_primary_ipv4();
    hub.online = true;
    hub.enabled = true;
    hub.expanded = true;
    hub.canvas_x = 416.0f;
    hub.canvas_y = 248.0f;

    DeviceItem v_audio;
    v_audio.id = "hub_virt_mon";
    v_audio.name = "Монітор вокалу";
    v_audio.is_midi = false;
    v_audio.category = DeviceCategory::kVirtual;
    v_audio.icon = DeviceIconKind::kMonitorBus;
    v_audio.channels = 4;
    v_audio.input_channels = 4;
    v_audio.output_channels = 4;
    v_audio.channel_labels = {"Вокал", "Мікс L", "Мікс R", "Клік"};
    v_audio.enabled = true;
    hub.devices.push_back(std::move(v_audio));

    DeviceItem v_midi;
    v_midi.id = "hub_virt_midi";
    v_midi.name = "Спільна MIDI-шина";
    v_midi.is_midi = true;
    v_midi.category = DeviceCategory::kVirtual;
    v_midi.icon = DeviceIconKind::kMidiBus;
    v_midi.channels = 4;
    v_midi.enabled = true;
    hub.devices.push_back(std::move(v_midi));

    hosts_.push_back(std::move(hub));
}

void AudioServerEngine::init_default_scenes_locked() {
    if (!scenes_.empty()) return;
    RoutingScene sc1;
    sc1.id = "sc_hub";
    sc1.name = "NVA Hub (Студійний)";
    sc1.description = "Локальні пристрої та хости → NVA Hub";
    sc1.icon = "hub";
    sc1.midi_domain = false;
    if (hosts_.size() >= 2 && !hosts_[0].devices.empty()) {
        PatchRoute r;
        r.id = "sc1_r1";
        r.src_host_id = hosts_[0].id;
        r.src_device_id = hosts_[0].devices[0].id;
        r.dst_host_id = hosts_[1].id;
        r.is_block_link = false;
        r.is_midi = hosts_[0].devices[0].is_midi;
        r.channel_count = hosts_[0].devices[0].channels;
        r.color_index = 0;
        sc1.routes.push_back(r);
    }
    scenes_.push_back(std::move(sc1));

    RoutingScene sc2;
    sc2.id = "sc_bridge";
    sc2.name = "Двосторонній міст (↔)";
    sc2.description = "Повний двосторонній обмін блоків";
    sc2.icon = "routing";
    sc2.midi_domain = false;
    if (hosts_.size() >= 2) {
        PatchRoute r;
        r.id = "sc2_r1";
        r.src_host_id = hosts_[0].id;
        r.dst_host_id = hosts_[1].id;
        r.is_block_link = true;
        r.bidirectional = true;
        r.color_index = 1;
        sc2.routes.push_back(r);
    }
    scenes_.push_back(std::move(sc2));
}

void AudioServerEngine::load_demo_studio_topology() {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        bool has_win = false, has_ph1 = false, has_ph2 = false;
        for (const auto& h : hosts_) {
            if (h.name == "Studio-PC-Main") has_win = true;
            if (h.name.find("iPhone 15 Pro") != std::string::npos) has_ph1 = true;
            if (h.name.find("Pixel 9") != std::string::npos) has_ph2 = true;
        }
        std::string win_id, win_daw_id, ph1_id, hub_id, hub_vocal_id, local_audio_id, local_midi_id;
        for (const auto& h : hosts_) {
            if (h.is_local) {
                for (const auto& d : h.devices) {
                    if (!d.is_midi && local_audio_id.empty()) local_audio_id = d.id;
                    if (d.is_midi && local_midi_id.empty()) local_midi_id = d.id;
                }
            }
            if (h.is_nva_hub && hub_id.empty()) {
                hub_id = h.id;
                for (const auto& d : h.devices) {
                    if (!d.is_midi && d.category == DeviceCategory::kVirtual && hub_vocal_id.empty()) {
                        hub_vocal_id = d.id;
                    }
                }
            }
        }

        // Add combined device on local host if none exists
        if (!hosts_.empty()) {
            bool has_comb = false;
            std::vector<std::string> mems;
            for (const auto& d : hosts_[0].devices) {
                if (d.category == DeviceCategory::kCombined) has_comb = true;
                else if (!d.is_midi && mems.size() < 2) mems.push_back(d.id);
            }
            if (!has_comb && mems.size() >= 2) {
                DeviceItem comb;
                comb.id = "demo_local_comb";
                comb.name = "Комбінований інтерфейс";
                comb.category = DeviceCategory::kCombined;
                comb.icon = DeviceIconKind::kCombined;
                comb.member_ids = mems;
                comb.clock_source = mems[0];
                comb.channels = 10;
                comb.input_channels = 10;
                comb.output_channels = 10;
                hosts_[0].devices.push_back(std::move(comb));
            }
        }

        if (!has_win) {
            HostNode w;
            w.id = "demo_win";
            win_id = w.id;
            w.name = "Studio-PC-Main";
            w.os = "Windows";
            w.ip = "198.51.100.14";
            w.rx_port = 5004;
            w.tx_port = 5005;
            w.is_manual = true;
            w.online = true;
            w.enabled = true;
            w.expanded = true;
            w.rtt_ms = 2;
            w.canvas_x = 416.0f;
            w.canvas_y = 32.0f;

            DeviceItem daw;
            daw.id = "demo_win_daw";
            win_daw_id = daw.id;
            daw.name = "Ableton / ASIO Bus";
            daw.category = DeviceCategory::kLocalSystem;
            daw.icon = DeviceIconKind::kVirtualBus;
            daw.backend_tag = "ASIO";
            daw.channels = 8;
            daw.input_channels = 8;
            daw.output_channels = 8;
            daw.can_resample = true;
            daw.supported_rates = {44100, 48000, 88200, 96000, 192000};
            daw.remote_sample_rate = 48000;
            daw.channel_labels = {"Мастер L", "Мастер R", "Барабани L", "Барабани R",
                                  "Бас", "Клавіші", "Клік", "Підказки"};
            w.devices.push_back(std::move(daw));

            DeviceItem rme;
            rme.id = "demo_win_rme";
            rme.name = "RME Babyface Pro";
            rme.category = DeviceCategory::kLocalPhysical;
            rme.icon = DeviceIconKind::kAudioInterface;
            rme.backend_tag = "ASIO";
            rme.channels = 8;
            rme.input_channels = 8;
            rme.output_channels = 8;
            rme.can_resample = true;
            rme.supported_rates = {44100, 48000, 88200, 96000, 192000};
            rme.remote_sample_rate = 96000;
            rme.channel_routes["demo_win_daw:0>0"] = {0.0f, false};
            rme.channel_routes["demo_win_daw:1>1"] = {0.0f, false};
            w.devices.push_back(std::move(rme));

            DeviceItem midi;
            midi.id = "demo_win_midi";
            midi.name = "Studio-PC MIDI";
            midi.is_midi = true;
            midi.category = DeviceCategory::kLocalSystem;
            midi.icon = DeviceIconKind::kMidiBus;
            midi.channels = 16;
            w.devices.push_back(std::move(midi));

            hosts_.push_back(std::move(w));
        }

        if (!has_ph1) {
            HostNode p1;
            p1.id = "demo_phone1";
            ph1_id = p1.id;
            p1.name = "iPhone 15 Pro · Вокал";
            p1.os = "iOS";
            p1.ip = "198.51.100.41";
            p1.rx_port = 5020;
            p1.tx_port = 5020;
            p1.is_manual = true;
            p1.is_mobile_monitor = true;
            p1.online = true;
            p1.enabled = true;
            p1.expanded = false;
            p1.rtt_ms = 4;
            p1.canvas_x = 796.0f;
            p1.canvas_y = 32.0f;

            DeviceItem iem;
            iem.id = "demo_ph1_iem";
            iem.name = "Вушний монітор";
            iem.category = DeviceCategory::kLocalSystem;
            iem.icon = DeviceIconKind::kHeadphones;
            iem.channels = 2;
            iem.can_resample = true;
            iem.supported_rates = {44100, 48000};
            iem.remote_sample_rate = 0;  // auto
            iem.channel_labels = {"Лівий L", "Правий R"};
            p1.devices.push_back(std::move(iem));

            DeviceItem mic;
            mic.id = "demo_ph1_mic";
            mic.name = "Мікрофон iPhone";
            mic.category = DeviceCategory::kLocalPhysical;
            mic.icon = DeviceIconKind::kMicrophone;
            mic.channels = 1;
            mic.enabled = false;
            mic.can_resample = false;
            mic.remote_sample_rate = 48000;
            mic.channel_labels = {"Моно"};
            p1.devices.push_back(std::move(mic));

            hosts_.push_back(std::move(p1));
        }

        if (!has_ph2) {
            HostNode p2;
            p2.id = "demo_phone2";
            p2.name = "Pixel 9 · Барабани";
            p2.os = "Android";
            p2.ip = "198.51.100.48";
            p2.rx_port = 5020;
            p2.tx_port = 5020;
            p2.is_manual = true;
            p2.is_mobile_monitor = true;
            p2.online = true;
            p2.enabled = true;
            p2.expanded = false;
            p2.rtt_ms = 5;
            p2.canvas_x = 796.0f;
            p2.canvas_y = 248.0f;

            DeviceItem iem;
            iem.id = "demo_ph2_iem";
            iem.name = "Вушний монітор";
            iem.category = DeviceCategory::kLocalSystem;
            iem.icon = DeviceIconKind::kHeadphones;
            iem.channels = 2;
            iem.can_resample = false;
            iem.remote_sample_rate = 48000;
            iem.channel_labels = {"Лівий L", "Правий R"};
            p2.devices.push_back(std::move(iem));

            hosts_.push_back(std::move(p2));
        }

        if (routes_.empty() && !hub_id.empty()) {
            auto push_rt = [&](const std::string& sh, const std::string& sd, const std::string& dh,
                               bool midi, int ch, int col) {
                if (sh.empty() || dh.empty()) return;
                PatchRoute r;
                r.id = gen_id("rt");
                r.src_host_id = sh;
                r.src_device_id = sd;
                r.dst_host_id = dh;
                r.is_block_link = sd.empty();
                r.is_midi = midi;
                r.channel_count = ch;
                r.color_index = col;
                routes_.push_back(std::move(r));
            };
            if (!local_audio_id.empty()) push_rt("host_local", local_audio_id, hub_id, false, 8, 0);
            if (!win_id.empty() && !win_daw_id.empty()) {
                push_rt(win_id, win_daw_id, hub_id, false, 8, 5);
                push_rt(win_id, win_daw_id, "host_local", false, 8, 3);
            }
            if (!hub_vocal_id.empty() && !ph1_id.empty()) {
                push_rt(hub_id, hub_vocal_id, ph1_id, false, 4, 2);
            }
            if (!local_midi_id.empty()) {
                push_rt("host_local", local_midi_id, hub_id, true, 16, 10);
                if (!win_id.empty()) push_rt("host_local", local_midi_id, win_id, true, 16, 8);
            }
        }

        // Pre-populate virtual monitor channel routes inside NVA Hub
        if (!hub_id.empty() && !hub_vocal_id.empty() && !local_audio_id.empty() && !win_daw_id.empty()) {
            for (auto& h : hosts_) {
                if (h.id != hub_id) continue;
                for (auto& d : h.devices) {
                    if (d.id == hub_vocal_id && d.channel_routes.empty()) {
                        d.channel_routes[make_ch_route_key(local_audio_id, 0, 0)] = {0.0f, false};
                        d.channel_routes[make_ch_route_key(win_daw_id, 0, 1)] = {0.0f, false};
                        d.channel_routes[make_ch_route_key(win_daw_id, 1, 2)] = {0.0f, false};
                        d.channel_routes[make_ch_route_key(win_daw_id, 6, 3)] = {-3.0f, false};
                    }
                }
            }
        }

        if (ui_prefs_.matrix_block_id.empty() && !hub_id.empty()) {
            ui_prefs_.matrix_block_id = hub_id;
        }
        sync_received_device_badges_locked();
        rebuild_peer_links_locked();
    }
    save_state();
}

bool AudioServerEngine::start() {
    if (running_.load(std::memory_order_acquire)) return true;

    refresh_os_devices();

    PersistedState saved;
    const bool loaded = load_persisted_state(state_path_, saved);
    ProtocolSettings start_cfg;
    std::shared_ptr<cl::PersonalMonitorServer> old_mon;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (loaded) {
            settings_ = saved.settings;
            ui_prefs_ = saved.ui;
            if (!saved.mixer_channels.empty()) {
                for (size_t i = 0; i < std::min(mixer_channels_.size(), saved.mixer_channels.size()); ++i) {
                    mixer_channels_[i] = saved.mixer_channels[i];
                }
            }
            device_monitor_strips_ = saved.device_monitor_strips;
            master_gain_db_ = saved.master_gain_db;
            master_mute_ = saved.master_mute;
            monitor_dsp_ = saved.monitor_dsp;
            if (!saved.latency_presets.empty()) latency_presets_ = saved.latency_presets;
            scenes_ = saved.scenes;
        }

        init_default_topology_locked();

        if (loaded) {
            for (const auto& d : saved.local_custom_devices) {
                hosts_[0].devices.push_back(d);
            }
            for (auto& d : hosts_[0].devices) {
                if (auto it = saved.local_device_routes.find(d.id); it != saved.local_device_routes.end()) {
                    d.channel_routes = it->second;
                }
            }
            if (!saved.custom_hosts.empty()) {
                hosts_.erase(hosts_.begin() + 1, hosts_.end());
                for (const auto& ch : saved.custom_hosts) {
                    hosts_.push_back(ch);
                }
            }
            routes_ = saved.routes;
            sync_received_device_badges_locked();
        }

        init_default_scenes_locked();

        if (ui_prefs_.matrix_block_id.empty()) {
            ui_prefs_.matrix_block_id = hosts_.size() > 1 ? hosts_[1].id : hosts_[0].id;
        }
        if (ui_prefs_.active_monitor_output_uid.empty()) {
            for (const auto& d : os_audio_) {
                if (d.output_channels > 0) {
                    ui_prefs_.active_monitor_output_uid = d.uid;
                    break;
                }
            }
        }

        cl_set_simd_enabled(settings_.simd_enabled ? 1 : 0);

        for (int ch = 0; ch < kMaxServerChannels; ++ch) {
            cl::PersonalMonitorChannelMix mix;
            mix.gain_db = mixer_channels_[size_t(ch)].gain_db;
            mix.pan = mixer_channels_[size_t(ch)].pan;
            mix.mute = mixer_channels_[size_t(ch)].mute;
            mix.solo = mixer_channels_[size_t(ch)].solo;
            local_monitor_bus_.set_channel_mix(ch, mix);
        }
        cl::PersonalMonitorDspParams dsp{};
        dsp.hpf_enabled = monitor_dsp_.hpf_enabled;
        dsp.hpf_hz = monitor_dsp_.hpf_hz;
        dsp.eq_enabled = monitor_dsp_.eq_enabled;
        dsp.eq_low_db = monitor_dsp_.eq_low_db;
        dsp.eq_mid_hz = monitor_dsp_.eq_mid_hz;
        dsp.eq_mid_db = monitor_dsp_.eq_mid_db;
        dsp.eq_high_db = monitor_dsp_.eq_high_db;
        dsp.comp_enabled = monitor_dsp_.comp_enabled;
        dsp.comp_thresh_db = monitor_dsp_.comp_thresh_db;
        dsp.comp_ratio = monitor_dsp_.comp_ratio;
        dsp.comp_attack_ms = monitor_dsp_.comp_attack_ms;
        dsp.comp_release_ms = monitor_dsp_.comp_release_ms;
        dsp.comp_makeup_db = monitor_dsp_.comp_makeup_db;
        dsp.master_volume_db = master_gain_db_;
        dsp.master_mute = master_mute_;
        local_monitor_bus_.set_dsp(dsp);

        sync_all_rt_atomics_locked();
        rebuild_matrix_slots_locked();
        sync_local_channel_routes_to_matrix_locked();
        old_mon = swap_monitor_server_locked();
        restart_grid_node_locked();
        rebuild_peer_links_locked();
        start_cfg = settings_;
    }

    if (old_mon) old_mon->stop();
    start_aoip_receiver_with_config(start_cfg);
    restart_discovery_responder(start_cfg);

    matrix_.start();

    stop_req_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    service_thread_ = std::thread([this]() { server_loop(); });

    trigger_lan_discovery_async();
    return true;
}

void AudioServerEngine::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;

    stop_channel_test();
    stop_req_.store(true, std::memory_order_release);
    if (service_thread_.joinable()) service_thread_.join();
    if (disc_thread_.joinable()) disc_thread_.join();

    {
        std::lock_guard<std::mutex> dlk(disc_mu_);
        if (discovery_responder_) {
            discovery_responder_->stop();
            discovery_responder_.reset();
        }
    }

    stop_aoip_receiver_unlocked();
    {
        std::lock_guard<std::mutex> lk(net_mu_);
        peer_links_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(grid_mu_);
        grid_dsp_server_.reset();
        grid_node_.reset();
        grid_loopback_sw_.reset();
    }
    std::shared_ptr<cl::PersonalMonitorServer> old_mon;
    {
        std::lock_guard<std::mutex> mlk(mon_mu_);
        old_mon = std::move(monitor_server_);
    }
    if (old_mon) old_mon->stop();
    matrix_.stop();
    flush_dirty_state_if_due(cl::now_us(), true);
    save_state();
}

void AudioServerEngine::set_streaming_paused(bool paused) {
    streaming_paused_.store(paused, std::memory_order_release);
    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        for (auto& pl : peer_links_) {
            pl.active = !paused && pl.audio_routed;
        }
    }
    {
        std::lock_guard<std::mutex> tlk(tel_mu_);
        tel_.streaming_paused = paused;
        tel_.server_running = running_.load(std::memory_order_acquire) && !paused;
    }
}

void AudioServerEngine::set_primary_link_down(bool down) {
    primary_link_down_sim_.store(down, std::memory_order_release);
    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        for (auto& pl : peer_links_) {
            if (pl.sender) pl.sender->set_primary_link_down(down);
        }
    }
    if (auto mon = get_monitor_server()) {
        mon->set_primary_link_down(down);
    }
}

void AudioServerEngine::refresh_os_devices() {
    auto audio = enumerate_os_audio_devices();
    auto midi = enumerate_os_midi_devices();
    auto nics = enumerate_os_network_adapters(false);
    auto l2 = cl::grid::list_l2_adapters();

    std::lock_guard<std::mutex> lk(state_mu_);
    os_audio_ = std::move(audio);
    os_midi_ = std::move(midi);
    os_nics_ = std::move(nics);
    l2_adapters_ = std::move(l2);

    if (!hosts_.empty() && hosts_[0].is_local) {
        hosts_[0].ip = detect_primary_ipv4();
    }
}

void AudioServerEngine::trigger_grid_l2_discovery() {
    std::lock_guard<std::mutex> glk(grid_mu_);
    if (grid_node_) {
        grid_node_->broadcast_discovery_probe();
        grid_node_->announce_self();
    }
}

void AudioServerEngine::trigger_lan_discovery_async() {
    trigger_grid_l2_discovery();
    if (disc_busy_.exchange(true, std::memory_order_acq_rel)) return;
    if (disc_thread_.joinable()) disc_thread_.join();
    disc_thread_ = std::thread([this]() {
        uint16_t dport = cl::kAudioDiscoveryPort;
        uint16_t my_rx_port = cl::kAudioStreamPort;
        std::string pri_ip, sec_ip;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            dport = settings_.discovery_port;
            my_rx_port = settings_.aoip_rx_port;
            pri_ip = settings_.primary_nic_ip;
            sec_ip = settings_.secondary_nic_ip;
        }
        const uint16_t bound_rx = bound_aoip_rx_port();
        if (bound_rx != 0) my_rx_port = bound_rx;

        const auto nodes = cl::audio_discovery_scan(350, dport, pri_ip, sec_ip);
        // Collect ALL local IPv4 addresses across every NIC to prevent multi-NIC self-discovery.
        std::set<std::string> local_ips = {"127.0.0.1", detect_primary_ipv4()};
        for (const auto& a : enumerate_os_network_adapters(true)) {
            if (!a.ipv4.empty()) local_ips.insert(a.ipv4);
        }
        for (const auto& iface : cl::list_network_interfaces()) {
            if (!iface.ipv4.empty()) local_ips.insert(iface.ipv4);
        }

        {
            std::lock_guard<std::mutex> lk(state_mu_);
            bool topology_changed = false;
            for (const auto& n : nodes) {
                const uint16_t peer_rx = n.aoip_rx_port ? n.aoip_rx_port : n.stream_port;
                if (local_ips.count(n.ip) > 0 && (peer_rx == my_rx_port || n.stream_port == my_rx_port)) {
                    continue;
                }
                bool exists = false;
                for (auto& h : hosts_) {
                    if (!h.is_local && !h.is_nva_hub && h.ip == n.ip && h.rx_port == peer_rx) {
                        h.online = true;
                        h.rtt_ms = n.rtt_ms;
                        if (!n.device_name.empty()) h.name = n.device_name;
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    HostNode h;
                    h.id = gen_id("host_lan");
                    h.name = n.device_name.empty() ? (n.hostname.empty() ? n.ip : n.hostname) : n.device_name;
                    h.os = n.os.empty() ? "LAN" : n.os;
                    h.ip = n.ip;
                    h.rx_port = peer_rx;
                    h.tx_port = n.aoip_tx_port ? n.aoip_tx_port : peer_rx;
                    h.online = true;
                    h.enabled = true;
                    h.expanded = false;
                    h.rtt_ms = n.rtt_ms;
                    h.canvas_x = 416.0f + float((hosts_.size() % 3) * 360);
                    h.canvas_y = 32.0f + float((hosts_.size() / 3) * 220);

                    DeviceItem aoip;
                    aoip.id = gen_id("dev_aoip");
                    aoip.name = n.audio_driver.empty() ? "CrossLink AoIP Bus" : n.audio_driver;
                    aoip.category = DeviceCategory::kLocalSystem;
                    aoip.icon = DeviceIconKind::kVirtualBus;
                    aoip.channels = n.audio_channels ? int(n.audio_channels) : 8;
                    aoip.input_channels = aoip.channels;
                    aoip.output_channels = aoip.channels;
                    aoip.can_resample = true;
                    aoip.supported_rates = {44100, 48000, 88200, 96000, 192000};
                    aoip.remote_sample_rate = 0;
                    h.devices.push_back(std::move(aoip));
                    hosts_.push_back(std::move(h));
                    topology_changed = true;
                }
            }
            if (topology_changed) {
                rebuild_peer_links_locked();
            }
        }
        disc_busy_.store(false, std::memory_order_release);
    });
}

std::vector<OsAudioDevice> AudioServerEngine::os_audio_devices() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return os_audio_;
}

std::vector<OsMidiDevice> AudioServerEngine::os_midi_devices() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return os_midi_;
}

std::vector<OsNetAdapter> AudioServerEngine::network_adapters() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return os_nics_;
}

std::vector<cl::grid::L2AdapterInfo> AudioServerEngine::l2_adapters() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return l2_adapters_;
}

ProtocolSettings AudioServerEngine::settings() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return settings_;
}

void AudioServerEngine::apply_settings(const ProtocolSettings& next, bool broadcast_control_sync) {
    ProtocolSettings clean = next;
    if (clean.sample_rate != 44100 && clean.sample_rate != 48000 &&
        clean.sample_rate != 96000 && clean.sample_rate != 192000) {
        clean.sample_rate = 48000;
    }
    clean.bitrate_kbps_per_ch = std::clamp(clean.bitrate_kbps_per_ch, 64, 320);
    clean.buffer_latency_ms = std::clamp(clean.buffer_latency_ms, 1, 2000);
    const int max_ch = (clean.transport == TransportProtocol::kGridL2Ethernet) ? 256 : 64;
    clean.stream_channels = std::clamp(clean.stream_channels, 2, max_ch);
    clean.wifi_stagger_us = std::clamp<uint32_t>(clean.wifi_stagger_us, 0, 10000);
    clean.underrun_prefill_pct = std::clamp(clean.underrun_prefill_pct, 10, 100);
    clean.adaptive_max_ms = std::clamp(clean.adaptive_max_ms, 20, 500);
    clean.max_resample_ppm = std::clamp(clean.max_resample_ppm, 50.0, 5000.0);
    clean.mtu = std::clamp(clean.mtu, 512, 9000);
    clean.monitor_flow_channels = std::clamp(clean.monitor_flow_channels, 2, 16);
    clean.grid_vlan_id = std::clamp(clean.grid_vlan_id, 0, 4094);
    clean.grid_pcp = std::clamp(clean.grid_pcp, 0, 7);
    clean.grid_clock_priority = std::clamp(clean.grid_clock_priority, 0, 255);
    if (clean.matrix_buffer_frames != 128 && clean.matrix_buffer_frames != 256 &&
        clean.matrix_buffer_frames != 512) {
        clean.matrix_buffer_frames = 256;
    }
    if (clean.studio_broadcast_name.empty()) {
        clean.studio_broadcast_name = "CrossLink Controller";
    }

    const uint32_t native_lat = uint32_t(std::clamp(clean.buffer_latency_ms, 2, 2000));
    const int new_native_sr = to_native_sample_rate(clean.sample_rate);

    bool need_rx_restart = false;
    bool need_mon_restart = false;
    bool need_grid_restart = false;
    bool need_peer_rebuild = false;
    bool need_disc_restart = false;
    std::shared_ptr<cl::PersonalMonitorServer> old_mon;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const int old_native_sr = to_native_sample_rate(settings_.sample_rate);
        need_rx_restart = (new_native_sr != old_native_sr ||
                           clean.aoip_rx_port != settings_.aoip_rx_port ||
                           clean.primary_nic_ip != settings_.primary_nic_ip);
        need_mon_restart = (clean.monitor_server_enabled != settings_.monitor_server_enabled ||
                            clean.monitor_port != settings_.monitor_port ||
                            clean.primary_nic_ip != settings_.primary_nic_ip ||
                            new_native_sr != old_native_sr);
        need_grid_restart = (clean.transport != settings_.transport ||
                             clean.grid_adapter_name != settings_.grid_adapter_name ||
                             new_native_sr != old_native_sr);
        need_peer_rebuild = (new_native_sr != old_native_sr ||
                             clean.primary_nic_ip != settings_.primary_nic_ip ||
                             clean.secondary_nic_ip != settings_.secondary_nic_ip ||
                             clean.aoip_tx_port != settings_.aoip_tx_port ||
                             clean.mtu != settings_.mtu);
        need_disc_restart = (clean.discovery_port != settings_.discovery_port ||
                             clean.aoip_rx_port != settings_.aoip_rx_port ||
                             clean.primary_nic_ip != settings_.primary_nic_ip ||
                             clean.secondary_nic_ip != settings_.secondary_nic_ip ||
                             clean.studio_broadcast_name != settings_.studio_broadcast_name);
        settings_ = clean;
        rt_stream_channels_.store(std::clamp(settings_.stream_channels, 2, 64), std::memory_order_relaxed);
        rt_stream_type_.store(int(settings_.stream_type), std::memory_order_relaxed);

        if (!hosts_.empty() && hosts_[0].is_local) {
            hosts_[0].rx_port = settings_.aoip_rx_port;
            hosts_[0].tx_port = settings_.aoip_tx_port;
        }

        cl_set_simd_enabled(settings_.simd_enabled ? 1 : 0);
        matrix_.set_feedback_guard(settings_.feedback_loop_guard);
        matrix_.set_buffer_size(settings_.matrix_buffer_frames);
        patchbay_.set_sample_rate(uint32_t(new_native_sr));

        const bool det_playout =
            settings_.deterministic_playout ||
            settings_.clock_sync_mode == ClockSyncMode::kDeterministicPlayout;

        if (!need_rx_restart) {
            std::lock_guard<std::mutex> nlk(net_mu_);
            if (aoip_rx_) {
                aoip_rx_->set_latency_ms(native_lat);
                aoip_rx_->set_adaptive_jitter(settings_.latency_mode == LatencyMode::kAdaptive);
                aoip_rx_->audio_matrix().set_adaptive_jitter(
                    settings_.latency_mode == LatencyMode::kAdaptive, 2,
                    uint32_t(settings_.adaptive_max_ms));
                aoip_rx_->set_deterministic_playout(det_playout, settings_.max_resample_ppm);
                aoip_rx_->audio_matrix().set_max_resample_ppm(settings_.max_resample_ppm);
                aoip_rx_->audio_matrix().set_atomic_frame_lock(settings_.atomic_frame_lock);
                aoip_rx_->audio_matrix().set_underrun_prefill(settings_.underrun_prefill,
                                                              uint32_t(settings_.underrun_prefill_pct));
                aoip_rx_->set_midi_only(settings_.stream_type == StreamTypeMode::kMidiOnly);
            }
        }

        if (need_peer_rebuild) {
            rebuild_peer_links_locked();
        } else {
            std::lock_guard<std::mutex> nlk(net_mu_);
            const auto cp = to_crosslink_codec(settings_.audio_format, settings_.bitrate_kbps_per_ch);
            for (auto& pl : peer_links_) {
                if (!pl.sender) continue;
                pl.sender->set_latency_ms(native_lat);
                pl.sender->set_audio_codec_profile(cp);
                pl.sender->set_wifi_redundancy(settings_.fec_and_wifi_redundancy, settings_.wifi_stagger_us);
                pl.sender->set_midi_only(settings_.stream_type == StreamTypeMode::kMidiOnly);
                pl.sender->set_network_interfaces(settings_.primary_nic_ip, settings_.secondary_nic_ip);
            }
        }

        {
            std::lock_guard<std::mutex> tlk(test_mu_);
            const auto cp = to_crosslink_codec(settings_.audio_format, settings_.bitrate_kbps_per_ch);
            if (test_tx_) {
                test_tx_->set_latency_ms(native_lat);
                test_tx_->set_audio_codec_profile(cp);
                test_tx_->set_wifi_redundancy(settings_.fec_and_wifi_redundancy, settings_.wifi_stagger_us);
                test_tx_->set_midi_only(settings_.stream_type == StreamTypeMode::kMidiOnly);
            }
            if (test_rx_) {
                test_rx_->set_latency_ms(native_lat);
                test_rx_->set_adaptive_jitter(settings_.latency_mode == LatencyMode::kAdaptive);
                test_rx_->audio_matrix().set_adaptive_jitter(
                    settings_.latency_mode == LatencyMode::kAdaptive, 2,
                    uint32_t(settings_.adaptive_max_ms));
                test_rx_->set_deterministic_playout(det_playout, settings_.max_resample_ppm);
                test_rx_->audio_matrix().set_max_resample_ppm(settings_.max_resample_ppm);
                test_rx_->audio_matrix().set_atomic_frame_lock(settings_.atomic_frame_lock);
                test_rx_->audio_matrix().set_underrun_prefill(settings_.underrun_prefill,
                                                              uint32_t(settings_.underrun_prefill_pct));
                test_rx_->set_midi_only(settings_.stream_type == StreamTypeMode::kMidiOnly);
            }
        }

        if (need_mon_restart) {
            old_mon = swap_monitor_server_locked();
        } else if (auto mon = get_monitor_server()) {
            mon->set_studio_name(settings_.studio_broadcast_name);
            mon->set_wifi_redundancy(settings_.fec_and_wifi_redundancy, settings_.wifi_stagger_us);
            mon->set_multichannel_flow(settings_.monitor_flow_enabled,
                                       uint8_t(settings_.monitor_flow_channels));
            mon->set_network_interfaces(settings_.primary_nic_ip, settings_.secondary_nic_ip);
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
                grid_node_->set_audio_format(settings_.audio_format == AudioFormatMode::kPcm32f
                                                 ? cl::grid::L2AudioFormat::kFloat32
                                                 : cl::grid::L2AudioFormat::kPcm24Packed);
            }
        }
    }

    // Perform thread-joining restarts OUTSIDE state_mu_ to prevent deadlock with ControlSync callbacks!
    if (old_mon) old_mon->stop();
    if (need_rx_restart) {
        stop_aoip_receiver_unlocked();
        start_aoip_receiver_with_config(clean);
    }
    if (need_disc_restart && running_.load(std::memory_order_acquire)) {
        restart_discovery_responder(clean);
    }
    if (broadcast_control_sync && clean.control_sync_enabled) {
        std::lock_guard<std::mutex> lk(state_mu_);
        broadcast_control_sync_locked();
    }
    {
        std::lock_guard<std::mutex> tlk(tel_mu_);
        tel_.is_native_protocol = is_native_protocol(clean.transport);
        tel_.protocol_uses_ip = protocol_uses_ip(clean.transport);
        tel_.sample_rate = clean.sample_rate;
        tel_.native_sample_rate = to_native_sample_rate(clean.sample_rate);
        tel_.target_latency_ms = clean.buffer_latency_ms;
        tel_.adaptive_mode = (clean.latency_mode == LatencyMode::kAdaptive);
        tel_.codec_short_label = codec_display_name(clean.audio_format);
        tel_.transport_short = transport_short_name(clean.transport);
    }
    mark_state_dirty();
}

void AudioServerEngine::broadcast_control_sync_locked() {
    cl::ControlSyncPayload cs{};
    cs.revision = ++control_sync_rev_;
    cs.origin_id = local_origin_id_;
    cs.audio_channels = uint16_t(std::clamp(settings_.stream_channels, 2, 64));
    cs.audio_bitrate_kbps =
        (settings_.audio_format == AudioFormatMode::kOpusLL ||
         settings_.audio_format == AudioFormatMode::kImaAdpcm)
            ? uint16_t(std::clamp(settings_.bitrate_kbps_per_ch, 64, 256))
            : 0;
    cs.target_buffer_ms = uint16_t(std::clamp(settings_.buffer_latency_ms, 2, 2000));
    cs.latency_mode = settings_.latency_mode == LatencyMode::kAdaptive ? 1 : 0;
    cs.midi_only = settings_.stream_type == StreamTypeMode::kMidiOnly ? 1 : 0;
    cs.active_preset_id = -1;
    cs.flags = master_mute_ ? cl::kControlSyncMuteAll : 0;
    cs.master_gain_cb = int16_t(std::clamp(int(std::lrint(master_gain_db_ * 100.0f)), -6000, 1200));
    cs.audio_codec = uint8_t(to_crosslink_codec(settings_.audio_format, settings_.bitrate_kbps_per_ch));

    std::lock_guard<std::mutex> nlk(net_mu_);
    for (auto& pl : peer_links_) {
        if (pl.sender) pl.sender->send_control_sync(cs);
    }
    if (aoip_rx_) aoip_rx_->send_control_sync(cs);
}

void AudioServerEngine::handle_incoming_control_sync(const cl::ControlSyncPayload& cs) {
    if (cs.origin_id == local_origin_id_) return;
    // Defer application to server_loop() so AudioSender/AudioReceiver callbacks never
    // re-enter net_mu_ / state_mu_ or block real-time audio threads.
    std::lock_guard<std::mutex> lk(cs_pending_mu_);
    cs_pending_payload_ = cs;
    cs_pending_ = true;
}

void AudioServerEngine::process_pending_control_sync() {
    cl::ControlSyncPayload cs{};
    {
        std::lock_guard<std::mutex> lk(cs_pending_mu_);
        if (!cs_pending_) return;
        cs = cs_pending_payload_;
        cs_pending_ = false;
    }
    ProtocolSettings updated;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (!settings_.control_sync_enabled) return;
        updated = settings_;
        if (cs.audio_channels >= 2 && cs.audio_channels <= 64) updated.stream_channels = cs.audio_channels;
        if (cs.target_buffer_ms >= 2 && cs.target_buffer_ms <= 2000) {
            updated.buffer_latency_ms = cs.target_buffer_ms;
        }
        updated.latency_mode = cs.latency_mode ? LatencyMode::kAdaptive : LatencyMode::kFixed;
        updated.stream_type = cs.midi_only ? StreamTypeMode::kMidiOnly : StreamTypeMode::kBoth;
        if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm16)) {
            updated.audio_format = AudioFormatMode::kPcm16;
        } else if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm24)) {
            updated.audio_format = AudioFormatMode::kPcm24;
        } else if (cs.audio_codec == uint8_t(cl::AudioCodecProfile::kPcm32F)) {
            updated.audio_format = AudioFormatMode::kPcm32f;
        } else if (cs.audio_bitrate_kbps > 0) {
            updated.audio_format = AudioFormatMode::kOpusLL;
            updated.bitrate_kbps_per_ch = cs.audio_bitrate_kbps;
        }
        master_gain_db_ = std::clamp(float(cs.master_gain_cb) / 100.0f, -60.0f, 12.0f);
        master_mute_ = (cs.flags & cl::kControlSyncMuteAll) != 0;
    }
    apply_settings(updated, false);
}

UiPreferences AudioServerEngine::ui_prefs() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return ui_prefs_;
}

void AudioServerEngine::set_ui_prefs(const UiPreferences& prefs) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const bool mon_out_changed =
            (prefs.active_monitor_output_uid != ui_prefs_.active_monitor_output_uid);
        ui_prefs_ = prefs;
        ui_prefs_.zoom_pct = std::clamp(ui_prefs_.zoom_pct, 70.0f, 200.0f);
        ui_prefs_.canvas_zoom = std::clamp(ui_prefs_.canvas_zoom, 0.5f, 1.6f);
        ui_prefs_.matrix_zoom = std::clamp(ui_prefs_.matrix_zoom, 0.7f, 1.5f);
        ui_prefs_.matrix_gain_db = std::clamp(ui_prefs_.matrix_gain_db, -24.0f, 6.0f);
        if (mon_out_changed) rebuild_matrix_slots_locked();
    }
    mark_state_dirty();
}

std::vector<HostNode> AudioServerEngine::hosts() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return hosts_;
}

std::string AudioServerEngine::local_host_id() const {
    return "host_local";
}

std::string AudioServerEngine::add_nva_hub(const std::string& name, const std::string& custom_icon,
                                           const std::vector<std::string>& initial_source_host_ids) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        int hub_count = 0;
        for (const auto& h : hosts_) {
            if (h.is_nva_hub) ++hub_count;
        }
        HostNode hub;
        hub.id = gen_id("hub");
        id = hub.id;
        hub.name = name.empty() ? ("NVA Hub " + std::to_string(hub_count + 1)) : name;
        hub.is_nva_hub = true;
        hub.custom_icon = custom_icon;
        hub.os = "Віртуальний мережевий аудіо хаб";
        hub.ip = detect_primary_ipv4();
        hub.online = true;
        hub.enabled = true;
        hub.expanded = true;
        hub.canvas_x = 416.0f + float((hub_count % 2) * 340);
        hub.canvas_y = 248.0f + float((hub_count / 2) * 210);

        DeviceItem bus;
        bus.id = gen_id("vbus");
        bus.name = "Віртуальна шина 1";
        bus.is_midi = false;
        bus.category = DeviceCategory::kVirtual;
        bus.icon = DeviceIconKind::kMonitorBus;
        bus.channels = 4;
        bus.input_channels = 4;
        bus.output_channels = 4;
        hub.devices.push_back(std::move(bus));
        hosts_.push_back(std::move(hub));

        for (const auto& src_hid : initial_source_host_ids) {
            if (src_hid.empty() || src_hid == id) continue;
            PatchRoute r;
            r.id = gen_id("blk");
            r.src_host_id = src_hid;
            r.dst_host_id = id;
            r.is_block_link = true;
            r.bidirectional = false;
            r.color_index = next_wire_color_locked();
            routes_.push_back(std::move(r));
        }
        ui_prefs_.matrix_block_id = id;
        sync_received_device_badges_locked();
        rebuild_peer_links_locked();
    }
    mark_state_dirty();
    return id;
}

bool AudioServerEngine::edit_host(const std::string& host_id, const std::string& new_name,
                                  const std::string& custom_icon, const std::string& new_ip,
                                  uint16_t new_rx_port, uint16_t new_tx_port) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            if (!new_name.empty()) h.name = new_name;
            h.custom_icon = custom_icon;
            if (h.is_manual && !new_ip.empty()) h.ip = new_ip;
            if (h.is_manual && new_rx_port > 0) h.rx_port = new_rx_port;
            if (h.is_manual && new_tx_port > 0) h.tx_port = new_tx_port;
            ok = true;
            break;
        }
        if (ok) {
            sync_received_device_badges_locked();
            rebuild_peer_links_locked();
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::remove_host(const std::string& host_id) {
    if (host_id == "host_local") return false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        std::set<std::string> rm_dev_ids;
        for (const auto& h : hosts_) {
            if (h.id == host_id) {
                for (const auto& d : h.devices) rm_dev_ids.insert(d.id);
            }
        }
        const size_t before = hosts_.size();
        hosts_.erase(std::remove_if(hosts_.begin(), hosts_.end(),
                                    [&](const HostNode& h) { return h.id == host_id; }),
                     hosts_.end());
        if (hosts_.size() == before) return false;

        routes_.erase(std::remove_if(routes_.begin(), routes_.end(),
                                     [&](const PatchRoute& r) {
                                         return r.src_host_id == host_id || r.dst_host_id == host_id;
                                     }),
                      routes_.end());
        // Clean dangling combined members and virtual channel routes
        for (auto& h : hosts_) {
            for (auto& d : h.devices) {
                d.member_ids.erase(std::remove_if(d.member_ids.begin(), d.member_ids.end(),
                                                  [&](const std::string& m) { return rm_dev_ids.count(m) > 0; }),
                                   d.member_ids.end());
                for (auto it = d.channel_routes.begin(); it != d.channel_routes.end();) {
                    std::string sdev;
                    int sc = 0, dc = 0;
                    if (parse_ch_route_key(it->first, sdev, sc, dc) && rm_dev_ids.count(sdev) > 0) {
                        it = d.channel_routes.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        if (ui_prefs_.matrix_block_id == host_id && !hosts_.empty()) {
            ui_prefs_.matrix_block_id = hosts_[0].id;
        }
        sync_received_device_badges_locked();
        rebuild_peer_links_locked();
    }
    mark_state_dirty();
    return true;
}

bool AudioServerEngine::set_host_enabled(const std::string& host_id, bool enabled) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id == host_id) {
                h.enabled = enabled;
                sync_received_device_badges_locked();
                rebuild_peer_links_locked();
                ok = true;
                break;
            }
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::set_host_expanded(const std::string& host_id, bool expanded) {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (auto& h : hosts_) {
        if (h.id == host_id) {
            h.expanded = expanded;
            return true;
        }
    }
    return false;
}

bool AudioServerEngine::set_host_received_expanded(const std::string& host_id, bool expanded) {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (auto& h : hosts_) {
        if (h.id == host_id) {
            h.received_expanded = expanded;
            return true;
        }
    }
    return false;
}

bool AudioServerEngine::set_host_canvas_pos(const std::string& host_id, float x, float y) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id == host_id) {
                h.canvas_x = x;
                h.canvas_y = y;
                ok = true;
                break;
            }
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

void AudioServerEngine::auto_layout_canvas() {
    std::lock_guard<std::mutex> lk(state_mu_);
    int col_remote = 0;
    int col_hub = 0;
    int col_mobile = 0;
    for (auto& h : hosts_) {
        if (h.is_local) {
            h.canvas_x = 36.0f;
            h.canvas_y = 32.0f;
        } else if (h.is_nva_hub) {
            h.canvas_x = 416.0f;
            h.canvas_y = 248.0f + float(col_hub++) * 220.0f;
        } else if (h.is_mobile_monitor) {
            h.canvas_x = 796.0f;
            h.canvas_y = 32.0f + float(col_mobile++) * 216.0f;
        } else {
            h.canvas_x = 416.0f;
            h.canvas_y = 32.0f + float(col_remote++) * 216.0f;
        }
    }
}

std::string AudioServerEngine::add_remote_host(const std::string& name, const std::string& ip,
                                               uint16_t rx_port, uint16_t tx_port, const std::string& os,
                                               int channels, const std::string& custom_icon) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        HostNode h;
        h.id = gen_id("host_ip");
        id = h.id;
        h.name = name.empty() ? ("Remote-" + os + " (" + ip + ")") : name;
        h.ip = ip;
        h.rx_port = rx_port ? rx_port : cl::kAudioStreamPort;
        h.tx_port = tx_port ? tx_port : h.rx_port;
        h.os = os.empty() ? "Windows" : os;
        h.is_manual = true;
        h.custom_icon = custom_icon;
        h.online = true;
        h.enabled = true;
        h.expanded = true;
        h.is_mobile_monitor = (h.os == "iOS" || h.os == "Android");
        h.canvas_x = h.is_mobile_monitor ? 796.0f : 416.0f;
        h.canvas_y = 32.0f + float((hosts_.size() % 4) * 200);

        DeviceItem bus;
        bus.id = gen_id("dev_net");
        bus.name = h.is_mobile_monitor ? "Вушний монітор" : "Мережевий мікс 1–" + std::to_string(std::clamp(channels, 1, 64));
        bus.is_midi = false;
        bus.category = DeviceCategory::kLocalSystem;
        bus.icon = h.is_mobile_monitor ? DeviceIconKind::kHeadphones : DeviceIconKind::kVirtualBus;
        bus.channels = std::clamp(channels, 1, 64);
        bus.input_channels = bus.channels;
        bus.output_channels = bus.channels;
        bus.can_resample = true;
        bus.supported_rates = {44100, 48000, 88200, 96000, 192000};
        bus.remote_sample_rate = 0;
        if (bus.channels == 2) bus.channel_labels = {"Лівий L", "Правий R"};
        h.devices.push_back(std::move(bus));

        if (!h.is_mobile_monitor) {
            DeviceItem sysout;
            sysout.id = gen_id("dev_sys");
            sysout.name = "Системний вихід";
            sysout.is_midi = false;
            sysout.category = DeviceCategory::kLocalPhysical;
            sysout.icon = DeviceIconKind::kHeadphones;
            sysout.channels = 2;
            sysout.can_resample = false;
            sysout.remote_sample_rate = 48000;
            sysout.channel_labels = {"Лівий L", "Правий R"};
            h.devices.push_back(std::move(sysout));

            DeviceItem midi;
            midi.id = gen_id("dev_midi");
            midi.name = "MIDI Port";
            midi.is_midi = true;
            midi.category = DeviceCategory::kLocalSystem;
            midi.icon = DeviceIconKind::kMidiBus;
            midi.channels = 16;
            h.devices.push_back(std::move(midi));
        }

        hosts_.push_back(std::move(h));
        rebuild_peer_links_locked();
    }
    save_state();
    return id;
}

std::string AudioServerEngine::add_local_device(const std::string& name, bool is_midi,
                                                DeviceCategory category, int channels,
                                                const std::string& custom_icon,
                                                const std::string& os_uid,
                                                const std::string& backend_tag) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (hosts_.empty()) return {};
        DeviceItem d;
        d.id = gen_id("loc_dev");
        id = d.id;
        d.name = name.empty() ? (is_midi ? "Новий MIDI-пристрій" : "Новий аудіопристрій") : name;
        d.is_midi = is_midi;
        d.category = category;
        d.custom_icon = custom_icon;
        d.icon = is_midi ? DeviceIconKind::kMidiKeyboard
                         : (category == DeviceCategory::kLocalSystem ? DeviceIconKind::kVirtualBus
                                                                     : DeviceIconKind::kAudioInterface);
        d.channels = std::clamp(channels, 1, is_midi ? 16 : 64);
        d.input_channels = d.channels;
        d.output_channels = d.channels;
        d.sample_rate = uint32_t(to_native_sample_rate(settings_.sample_rate));
        d.os_uid = os_uid;
        d.backend_tag = backend_tag.empty() ? (is_midi ? "MIDI" : "Local") : backend_tag;
        d.enabled = true;
        hosts_[0].devices.push_back(std::move(d));
        hosts_[0].expanded = true;
        sync_received_device_badges_locked();
    }
    save_state();
    return id;
}

std::string AudioServerEngine::add_virtual_device(
    const std::string& host_id, const std::string& name, bool is_midi, int channels,
    const std::string& custom_icon, const std::map<std::string, ChannelRoutePoint>& initial_routes) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id == host_id) {
                DeviceItem d;
                d.id = gen_id(is_midi ? "vmidi" : "vaudio");
                id = d.id;
                d.name = name.empty() ? (is_midi ? "Віртуальна MIDI-шина" : "Віртуальна аудіо-шина") : name;
                d.is_midi = is_midi;
                d.category = DeviceCategory::kVirtual;
                d.icon = is_midi ? DeviceIconKind::kMidiBus : DeviceIconKind::kMonitorBus;
                d.custom_icon = custom_icon;
                d.channels = std::clamp(channels, 1, is_midi ? 16 : 64);
                d.input_channels = d.channels;
                d.output_channels = d.channels;
                d.channel_routes = initial_routes;
                d.enabled = true;
                h.devices.push_back(std::move(d));
                h.expanded = true;
                break;
            }
        }
        sync_received_device_badges_locked();
    }
    save_state();
    return id;
}

std::string AudioServerEngine::add_combined_device(const std::string& host_id, const std::string& name,
                                                   const std::vector<std::string>& member_device_ids,
                                                   const std::string& clock_source, int channels,
                                                   bool is_midi, const std::string& custom_icon) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id == host_id) {
                DeviceItem d;
                d.id = gen_id("comb");
                id = d.id;
                d.name = name.empty() ? "Комбінований інтерфейс" : name;
                d.is_midi = is_midi;
                d.category = DeviceCategory::kCombined;
                d.icon = DeviceIconKind::kCombined;
                d.custom_icon = custom_icon;
                d.member_ids = member_device_ids;
                d.clock_source = clock_source.empty()
                                     ? (member_device_ids.empty() ? "MasterClock" : member_device_ids[0])
                                     : clock_source;
                int calc_ch = 0;
                for (const auto& mid : member_device_ids) {
                    if (const auto* md = find_device_locked(mid)) {
                        std::vector<std::string> vis;
                        calc_ch += int(resolve_device_channels_locked(*md, vis).size());
                    }
                }
                d.channels = std::clamp(calc_ch > 0 ? calc_ch : channels, 1, is_midi ? 16 : 64);
                d.input_channels = d.channels;
                d.output_channels = d.channels;
                d.enabled = true;
                h.devices.push_back(std::move(d));
                h.expanded = true;
                break;
            }
        }
        sync_received_device_badges_locked();
    }
    save_state();
    return id;
}

bool AudioServerEngine::edit_device(const std::string& host_id, const std::string& device_id,
                                    const std::string& new_name, int new_channels,
                                    const std::string& new_clock_source,
                                    const std::string& custom_icon,
                                    const std::vector<std::string>* new_member_ids,
                                    const std::map<std::string, ChannelRoutePoint>* new_routes) {
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == device_id) {
                    if (!new_name.empty()) d.name = new_name;
                    if (custom_icon != "__keep__") d.custom_icon = custom_icon;
                    if (new_member_ids) d.member_ids = *new_member_ids;
                    if (new_routes) d.channel_routes = *new_routes;
                    if (new_channels > 0) {
                        d.channels = std::clamp(new_channels, 1, d.is_midi ? 16 : 64);
                        d.input_channels = d.channels;
                        d.output_channels = d.channels;
                    }
                    if (!new_clock_source.empty()) d.clock_source = new_clock_source;
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            sync_received_device_badges_locked();
            sync_local_channel_routes_to_matrix_locked();
        }
    }
    if (found) save_state();
    return found;
}

bool AudioServerEngine::remove_device(const std::string& host_id, const std::string& device_id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto it = h.devices.begin(); it != h.devices.end(); ++it) {
                if (it->id == device_id) {
                    if (it->category == DeviceCategory::kReceived) {
                        const std::string link_id = it->received_link_id;
                        const std::string src_h = it->source_host_id;
                        const std::string src_d = it->source_device_id;
                        routes_.erase(
                            std::remove_if(routes_.begin(), routes_.end(),
                                           [&](const PatchRoute& r) {
                                               if (!link_id.empty() && r.id == link_id) return true;
                                               return r.dst_host_id == host_id &&
                                                      r.src_host_id == src_h &&
                                                      r.src_device_id == src_d;
                                           }),
                            routes_.end());
                    } else {
                        h.devices.erase(it);
                        routes_.erase(
                            std::remove_if(routes_.begin(), routes_.end(),
                                           [&](const PatchRoute& r) {
                                               return (r.src_host_id == host_id && r.src_device_id == device_id) ||
                                                      (r.dst_host_id == host_id && r.dst_device_id == device_id);
                                           }),
                            routes_.end());
                        // Clean up references in combined members & channel routes
                        for (auto& hb : hosts_) {
                            for (auto& dx : hb.devices) {
                                dx.member_ids.erase(std::remove(dx.member_ids.begin(), dx.member_ids.end(),
                                                                device_id),
                                                    dx.member_ids.end());
                                for (auto rit = dx.channel_routes.begin(); rit != dx.channel_routes.end();) {
                                    std::string sdev;
                                    int sc = 0, dc = 0;
                                    if (parse_ch_route_key(rit->first, sdev, sc, dc) && sdev == device_id) {
                                        rit = dx.channel_routes.erase(rit);
                                    } else {
                                        ++rit;
                                    }
                                }
                            }
                        }
                    }
                    sync_received_device_badges_locked();
                    rebuild_peer_links_locked();
                    removed = true;
                    break;
                }
            }
        }
    }
    if (removed) mark_state_dirty();
    return removed;
}

bool AudioServerEngine::set_device_enabled(const std::string& host_id, const std::string& device_id,
                                           bool enabled) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == device_id) {
                    d.enabled = enabled;
                    sync_received_device_badges_locked();
                    ok = true;
                    break;
                }
            }
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::set_device_expanded(const std::string& host_id, const std::string& device_id,
                                            bool expanded) {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (auto& h : hosts_) {
        if (h.id != host_id) continue;
        for (auto& d : h.devices) {
            if (d.id == device_id) {
                d.expanded = expanded;
                return true;
            }
        }
    }
    return false;
}

bool AudioServerEngine::set_remote_device_sample_rate(const std::string& host_id,
                                                      const std::string& device_id, int rate_hz) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == device_id && d.can_resample) {
                    d.remote_sample_rate = std::max(0, rate_hz);
                    ok = true;
                    break;
                }
            }
        }
    }
    if (ok) save_state();
    return ok;
}

const DeviceItem* AudioServerEngine::find_device_locked(const std::string& dev_id,
                                                        const HostNode** out_host) const {
    for (const auto& h : hosts_) {
        for (const auto& d : h.devices) {
            if (d.category == DeviceCategory::kReceived) continue;
            if (d.id == dev_id) {
                if (out_host) *out_host = &h;
                return &d;
            }
        }
    }
    return nullptr;
}

bool AudioServerEngine::combined_would_cycle_locked(const std::string& target_dev_id,
                                                    const std::string& candidate_dev_id,
                                                    std::vector<std::string>& visited) const {
    if (target_dev_id.empty()) return false;
    if (candidate_dev_id == target_dev_id) return true;
    if (std::find(visited.begin(), visited.end(), candidate_dev_id) != visited.end()) return false;
    visited.push_back(candidate_dev_id);
    const DeviceItem* cand = find_device_locked(candidate_dev_id);
    if (!cand || cand->category != DeviceCategory::kCombined) return false;
    for (const auto& m : cand->member_ids) {
        if (combined_would_cycle_locked(target_dev_id, m, visited)) return true;
    }
    return false;
}

bool AudioServerEngine::combined_would_cycle(const std::string& /*host_id*/,
                                             const std::string& target_dev_id,
                                             const std::string& candidate_dev_id) const {
    std::lock_guard<std::mutex> lk(state_mu_);
    std::vector<std::string> visited;
    return combined_would_cycle_locked(target_dev_id, candidate_dev_id, visited);
}

std::vector<DeviceChannelInfo> AudioServerEngine::resolve_device_channels_locked(
    const DeviceItem& dev, std::vector<std::string>& visited) const {
    std::vector<DeviceChannelInfo> out;
    if (std::find(visited.begin(), visited.end(), dev.id) != visited.end()) return out;
    visited.push_back(dev.id);

    // If received, resolve from source device
    if (dev.category == DeviceCategory::kReceived && !dev.source_device_id.empty()) {
        if (const DeviceItem* src = find_device_locked(dev.source_device_id)) {
            return resolve_device_channels_locked(*src, visited);
        }
    }

    if (dev.category == DeviceCategory::kCombined && !dev.member_ids.empty()) {
        int idx = 0;
        for (const auto& mid : dev.member_ids) {
            const DeviceItem* mdev = find_device_locked(mid);
            if (!mdev) continue;
            auto mchs = resolve_device_channels_locked(*mdev, visited);
            for (const auto& mc : mchs) {
                DeviceChannelInfo ci;
                ci.index = idx++;
                ci.label = mdev->name + " · " + mc.label;
                out.push_back(std::move(ci));
            }
        }
        if (!out.empty()) return out;
    }

    const int n = std::max(1, dev.channels);
    out.reserve(size_t(n));
    for (int i = 0; i < n; ++i) {
        DeviceChannelInfo ci;
        ci.index = i;
        if (i < int(dev.channel_labels.size()) && !dev.channel_labels[size_t(i)].empty()) {
            ci.label = dev.channel_labels[size_t(i)];
        } else {
            ci.label = (dev.is_midi ? "MIDI " : "Канал ") + std::to_string(i + 1);
        }

        if (dev.category == DeviceCategory::kVirtual) {
            std::string sources;
            for (const auto& [k, pt] : dev.channel_routes) {
                std::string sdev_id;
                int sc = 0, dc = 0;
                if (parse_ch_route_key(k, sdev_id, sc, dc) && dc == i) {
                    const DeviceItem* sdev = find_device_locked(sdev_id);
                    const std::string sname = sdev ? sdev->name : sdev_id;
                    if (!sources.empty()) sources += " + ";
                    sources += sname + " #" + std::to_string(sc + 1);
                    if (pt.mute) sources += " (M)";
                }
            }
            if (sources.empty()) {
                ci.empty = true;
                ci.src_text = "вільний";
            } else {
                ci.src_text = "← " + sources;
            }
        }
        out.push_back(std::move(ci));
    }
    return out;
}

std::vector<DeviceChannelInfo> AudioServerEngine::resolve_device_channels(
    const std::string& host_id, const std::string& device_id) const {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (const auto& h : hosts_) {
        if (h.id != host_id) continue;
        for (const auto& d : h.devices) {
            if (d.id == device_id) {
                std::vector<std::string> vis;
                return resolve_device_channels_locked(d, vis);
            }
        }
    }
    if (const DeviceItem* d = find_device_locked(device_id)) {
        std::vector<std::string> vis;
        return resolve_device_channels_locked(*d, vis);
    }
    return {};
}

int AudioServerEngine::resolve_device_channel_count(const std::string& host_id,
                                                    const std::string& device_id) const {
    const auto list = resolve_device_channels(host_id, device_id);
    return std::max(1, int(list.size()));
}

bool AudioServerEngine::set_device_channel_route(const std::string& host_id,
                                                 const std::string& dst_dev_id,
                                                 const std::string& src_dev_id, int src_ch, int dst_ch,
                                                 float gain_db, bool mute, std::string* out_error) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (settings_.feedback_loop_guard && src_dev_id == dst_dev_id) {
            if (out_error) *out_error = "Заблоковано захистом від зворотної петлі (Feedback Loop Guard)";
            return false;
        }
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == dst_dev_id && d.category != DeviceCategory::kReceived) {
                    d.channel_routes[make_ch_route_key(src_dev_id, src_ch, dst_ch)] = {
                        std::clamp(gain_db, -60.0f, 12.0f), mute};
                    ok = true;
                    break;
                }
            }
        }
        if (ok && host_id == "host_local") sync_local_channel_routes_to_matrix_locked();
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::remove_device_channel_route(const std::string& host_id,
                                                    const std::string& dst_dev_id,
                                                    const std::string& src_dev_id, int src_ch,
                                                    int dst_ch) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == dst_dev_id) {
                    ok = d.channel_routes.erase(make_ch_route_key(src_dev_id, src_ch, dst_ch)) > 0;
                    break;
                }
            }
        }
        if (ok && host_id == "host_local") sync_local_channel_routes_to_matrix_locked();
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::toggle_device_channel_route_mute(const std::string& host_id,
                                                         const std::string& dst_dev_id,
                                                         const std::string& src_dev_id, int src_ch,
                                                         int dst_ch) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == dst_dev_id) {
                    const std::string key = make_ch_route_key(src_dev_id, src_ch, dst_ch);
                    if (auto it = d.channel_routes.find(key); it != d.channel_routes.end()) {
                        it->second.mute = !it->second.mute;
                        ok = true;
                    }
                    break;
                }
            }
        }
        if (ok && host_id == "host_local") sync_local_channel_routes_to_matrix_locked();
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::add_virtual_channel_slot(const std::string& host_id,
                                                 const std::string& virt_dev_id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& h : hosts_) {
            if (h.id != host_id) continue;
            for (auto& d : h.devices) {
                if (d.id == virt_dev_id && d.category == DeviceCategory::kVirtual) {
                    const int max_c = d.is_midi ? 16 : 64;
                    if (d.channels < max_c) {
                        ++d.channels;
                        d.input_channels = d.channels;
                        d.output_channels = d.channels;
                        ok = true;
                    }
                    break;
                }
            }
        }
        if (ok) sync_received_device_badges_locked();
    }
    if (ok) save_state();
    return ok;
}

void AudioServerEngine::sync_local_channel_routes_to_matrix_locked() {
    matrix_.clear_crosspoints();
    for (const auto& r : routes_) {
        if (!r.is_midi || r.is_block_link) {
            const int src_slot = (r.src_host_id == "host_local") ? 0 : 1;
            const int dst_slot = (r.dst_host_id == "host_local") ? 0 : 1;
            if (src_slot != dst_slot) {
                matrix_.connect_slot_block(src_slot, dst_slot, std::min(r.channel_count, 64), r.gain_db,
                                           r.mute, !settings_.feedback_loop_guard);
                if (r.bidirectional) {
                    matrix_.connect_slot_block(dst_slot, src_slot, std::min(r.channel_count, 64), r.gain_db,
                                               r.mute, !settings_.feedback_loop_guard);
                }
            }
        }
    }
    if (hosts_.empty() || !hosts_[0].is_local) return;
    // Map local audio channel_routes involving SHM (slot 0) / AoIP received (slot 1) / Monitor Out (slot 2)
    for (const auto& dst : hosts_[0].devices) {
        if (dst.is_midi || dst.category == DeviceCategory::kReceived) continue;
        const int dst_slot = (dst.id == "sys_shm_daw_bus") ? 0 : 2;
        for (const auto& [k, pt] : dst.channel_routes) {
            std::string sdev_id;
            int sc = 0, dc = 0;
            if (!parse_ch_route_key(k, sdev_id, sc, dc)) continue;
            const HostNode* src_host = nullptr;
            find_device_locked(sdev_id, &src_host);
            const int src_slot = (src_host && !src_host->is_local) ? 1 : 0;
            if (src_slot != dst_slot && sc >= 0 && sc < 64 && dc >= 0 && dc < 64) {
                matrix_.set_crosspoint(src_slot, sc, dst_slot, dc, pt.gain_db, pt.mute,
                                       !settings_.feedback_loop_guard);
            }
        }
    }
}

std::vector<PatchRoute> AudioServerEngine::routes() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return routes_;
}

std::string AudioServerEngine::add_route(const std::string& src_host_id, const std::string& src_device_id,
                                         const std::string& dst_host_id, const std::string& dst_device_id,
                                         bool is_midi, int channel_count, std::string* out_error,
                                         bool bidirectional) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        // 1. Feedback loop guard on exact same device
        if (settings_.feedback_loop_guard && src_host_id == dst_host_id &&
            !src_device_id.empty() && src_device_id == dst_device_id) {
            if (out_error) *out_error = "Заблоковано захистом від зворотної петлі (Feedback Loop Guard)";
            return {};
        }
        // 2. Strict network link rule: must be between different blocks
        if (src_host_id == dst_host_id) {
            if (out_error) *out_error = "Неможливо підключити блок або пристрій до цього ж блоку";
            return {};
        }
        // 3. Strict rule from LANVID_FULL_SPEC §2.3: NEVER Device -> Device across network!
        if (!dst_device_id.empty()) {
            if (out_error) {
                *out_error = "Підключати пристрій напряму до іншого пристрою заборонено — підключіть до цільового блоку";
            }
            return {};
        }

        const bool is_block = src_device_id.empty();

        bool merged_existing = false;
        if (is_block) {
            // Check existing same-direction block link
            for (auto& r : routes_) {
                if (r.is_block_link && r.src_host_id == src_host_id && r.dst_host_id == dst_host_id) {
                    if (bidirectional) r.bidirectional = true;
                    sync_received_device_badges_locked();
                    sync_local_channel_routes_to_matrix_locked();
                    rebuild_peer_links_locked();
                    id = r.id;
                    merged_existing = true;
                    break;
                }
                // Reverse block link exists -> auto-merge into bidirectional (<->)!
                if (r.is_block_link && r.src_host_id == dst_host_id && r.dst_host_id == src_host_id) {
                    r.bidirectional = true;
                    sync_received_device_badges_locked();
                    sync_local_channel_routes_to_matrix_locked();
                    rebuild_peer_links_locked();
                    id = r.id;
                    merged_existing = true;
                    break;
                }
            }
        } else {
            // Check duplicate device -> block link
            for (const auto& r : routes_) {
                if (!r.is_block_link && r.src_host_id == src_host_id &&
                    r.src_device_id == src_device_id && r.dst_host_id == dst_host_id) {
                    return r.id;
                }
            }
        }

        if (!merged_existing) {
            int resolved_ch = channel_count;
            bool resolved_midi = is_midi;
            if (!is_block) {
                if (const DeviceItem* sd = find_device_locked(src_device_id)) {
                    resolved_midi = sd->is_midi;
                    if (resolved_ch <= 0) {
                        std::vector<std::string> vis;
                        resolved_ch = std::max(1, int(resolve_device_channels_locked(*sd, vis).size()));
                    }
                }
            }
            if (resolved_ch <= 0) resolved_ch = resolved_midi ? 16 : 8;

            PatchRoute r;
            r.id = gen_id(is_block ? "blk" : "rt");
            id = r.id;
            r.src_host_id = src_host_id;
            r.src_device_id = src_device_id;
            r.dst_host_id = dst_host_id;
            r.dst_device_id.clear();
            r.is_block_link = is_block;
            r.bidirectional = is_block && bidirectional;
            r.is_midi = resolved_midi;
            r.channel_count = std::clamp(resolved_ch, 1, 64);
            r.color_index = next_wire_color_locked();
            routes_.push_back(r);

            if (!resolved_midi || is_block) {
                const int src_slot = (src_host_id == "host_local") ? 0 : 1;
                const int dst_slot = (dst_host_id == "host_local") ? 0 : 1;
                if (src_slot != dst_slot) {
                    matrix_.connect_slot_block(src_slot, dst_slot, std::min(r.channel_count, 64), r.gain_db,
                                               r.mute, !settings_.feedback_loop_guard);
                    if (r.bidirectional) {
                        matrix_.connect_slot_block(dst_slot, src_slot, std::min(r.channel_count, 64),
                                                   r.gain_db, r.mute, !settings_.feedback_loop_guard);
                    }
                }
            }
            sync_received_device_badges_locked();
            rebuild_peer_links_locked();
        }
    }
    mark_state_dirty();
    return id;
}

bool AudioServerEngine::send_host_block(const std::string& src_host_id, const std::string& dst_host_id,
                                        std::string* out_error, bool bidirectional) {
    return !add_route(src_host_id, "", dst_host_id, "", false, 16, out_error, bidirectional).empty();
}

bool AudioServerEngine::update_route(const std::string& route_id, float gain_db, bool mute,
                                     int midi_ch_filter) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& r : routes_) {
            if (r.id == route_id) {
                r.gain_db = std::clamp(gain_db, -24.0f, 6.0f);
                r.mute = mute;
                r.midi_channel_filter = std::clamp(midi_ch_filter, 0, 16);
                ok = true;
                break;
            }
        }
        if (ok) {
            sync_received_device_badges_locked();
            sync_local_channel_routes_to_matrix_locked();
            rebuild_peer_links_locked();
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::set_route_bidirectional(const std::string& route_id, bool bidirectional) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& r : routes_) {
            if (r.id == route_id && r.is_block_link) {
                r.bidirectional = bidirectional;
                ok = true;
                break;
            }
        }
        if (ok) {
            sync_received_device_badges_locked();
            sync_local_channel_routes_to_matrix_locked();
            rebuild_peer_links_locked();
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::reverse_route_direction(const std::string& route_id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& r : routes_) {
            if (r.id == route_id && r.is_block_link) {
                std::swap(r.src_host_id, r.dst_host_id);
                ok = true;
                break;
            }
        }
        if (ok) {
            sync_received_device_badges_locked();
            sync_local_channel_routes_to_matrix_locked();
            rebuild_peer_links_locked();
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::set_route_color(const std::string& route_id, int color_index) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& r : routes_) {
            if (r.id == route_id) {
                r.color_index = ((color_index % kWirePaletteCount) + kWirePaletteCount) % kWirePaletteCount;
                ok = true;
                break;
            }
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

bool AudioServerEngine::remove_route(const std::string& route_id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const size_t before = routes_.size();
        routes_.erase(std::remove_if(routes_.begin(), routes_.end(),
                                     [&](const PatchRoute& r) { return r.id == route_id; }),
                      routes_.end());
        ok = routes_.size() != before;
        if (ok) {
            sync_received_device_badges_locked();
            sync_local_channel_routes_to_matrix_locked();
            rebuild_peer_links_locked();
        }
    }
    if (ok) mark_state_dirty();
    return ok;
}

void AudioServerEngine::clear_routes(bool midi_only_filter, bool audio_only_filter) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (!midi_only_filter && !audio_only_filter) {
            routes_.clear();
            for (auto& h : hosts_) {
                for (auto& d : h.devices) d.channel_routes.clear();
            }
            matrix_.clear_crosspoints();
            matrix_.clear_midi_crosspoints();
        } else {
            routes_.erase(std::remove_if(routes_.begin(), routes_.end(),
                                         [&](const PatchRoute& r) {
                                             if (r.is_block_link) return false;
                                             if (midi_only_filter) return r.is_midi;
                                             return !r.is_midi;
                                         }),
                          routes_.end());
            if (midi_only_filter) matrix_.clear_midi_crosspoints();
        }
        sync_received_device_badges_locked();
        sync_local_channel_routes_to_matrix_locked();
        rebuild_peer_links_locked();
    }
    mark_state_dirty();
}

void AudioServerEngine::sync_received_device_badges_locked() {
    // Strip existing derived kReceived entries
    for (auto& h : hosts_) {
        h.devices.erase(
            std::remove_if(h.devices.begin(), h.devices.end(),
                           [](const DeviceItem& d) { return d.category == DeviceCategory::kReceived; }),
            h.devices.end());
    }

    auto find_host = [&](const std::string& id) -> HostNode* {
        for (auto& h : hosts_) {
            if (h.id == id) return &h;
        }
        return nullptr;
    };

    // Transitive cycle-safe collection of received devices for each block (matching spec getReceivedDevices)
    std::function<std::vector<DeviceItem>(const std::string&, std::set<std::string>&,
                                          const std::string&)>
        collect_received = [&](const std::string& target_id, std::set<std::string>& visited,
                               const std::string& origin_exclude) -> std::vector<DeviceItem> {
        std::vector<DeviceItem> result;
        if (visited.count(target_id)) return result;
        visited.insert(target_id);
        std::set<std::string> seen_origin_dev_ids;

        auto push_item = [&](const HostNode& owner_host, const DeviceItem& src_dev,
                             const PatchRoute& link, bool via_block) {
            if (owner_host.id == origin_exclude) return;
            if (seen_origin_dev_ids.count(src_dev.id)) return;
            seen_origin_dev_ids.insert(src_dev.id);

            DeviceItem rx;
            rx.id = "rx_" + target_id + "_" + src_dev.id;
            rx.name = src_dev.name;
            rx.is_midi = src_dev.is_midi;
            rx.category = DeviceCategory::kReceived;
            rx.icon = src_dev.icon;
            rx.custom_icon = src_dev.custom_icon;
            std::vector<std::string> vis;
            rx.channels = std::max(1, int(resolve_device_channels_locked(src_dev, vis).size()));
            rx.input_channels = rx.channels;
            rx.output_channels = rx.channels;
            rx.enabled = owner_host.enabled && src_dev.enabled && !link.mute;
            rx.source_host_id = owner_host.id;
            rx.source_host_name = owner_host.name;
            rx.source_device_id = src_dev.id;
            rx.received_link_id = link.id;
            rx.received_via_block = via_block;
            rx.link_muted = link.mute;
            result.push_back(std::move(rx));
        };

        for (const auto& r : routes_) {
            if (!r.is_block_link) {
                if (r.dst_host_id != target_id) continue;
                const HostNode* sh = find_host(r.src_host_id);
                if (!sh) continue;
                const HostNode* owner = nullptr;
                const DeviceItem* sd = find_device_locked(r.src_device_id, &owner);
                if (sd && owner) {
                    push_item(*owner, *sd, r, false);
                }
            } else {
                std::string peer_src_id;
                if (r.dst_host_id == target_id) peer_src_id = r.src_host_id;
                else if (r.bidirectional && r.src_host_id == target_id) peer_src_id = r.dst_host_id;
                else continue;

                const HostNode* sh = find_host(peer_src_id);
                if (!sh || !sh->enabled) continue;
                for (const auto& sd : sh->devices) {
                    if (sd.category == DeviceCategory::kReceived) continue;
                    push_item(*sh, sd, r, true);
                }
                // Transitive propagation from peer_src_id (without cycling back to origin_exclude)
                auto sub = collect_received(peer_src_id, visited, origin_exclude);
                for (auto& srx : sub) {
                    if (srx.source_host_id == origin_exclude) continue;
                    if (seen_origin_dev_ids.count(srx.source_device_id)) continue;
                    seen_origin_dev_ids.insert(srx.source_device_id);
                    srx.id = "rx_" + target_id + "_" + srx.source_device_id;
                    srx.received_via_block = true;
                    srx.received_link_id = r.id;
                    srx.link_muted = srx.link_muted || r.mute;
                    srx.enabled = srx.enabled && !r.mute;
                    result.push_back(std::move(srx));
                }
            }
        }
        return result;
    };

    std::vector<std::vector<DeviceItem>> per_host_rx(hosts_.size());
    for (size_t i = 0; i < hosts_.size(); ++i) {
        std::set<std::string> vis;
        per_host_rx[i] = collect_received(hosts_[i].id, vis, hosts_[i].id);
    }
    for (size_t i = 0; i < hosts_.size(); ++i) {
        for (auto& rx : per_host_rx[i]) {
            hosts_[i].devices.push_back(std::move(rx));
        }
    }
}

bool AudioServerEngine::set_matrix_crosspoint(int src_slot, int src_ch, int dst_slot, int dst_ch,
                                              float gain_db, bool mute, std::string* out_error) {
    const auto res = matrix_.set_crosspoint(src_slot, src_ch, dst_slot, dst_ch, gain_db, mute,
                                            !settings_.feedback_loop_guard);
    if (res == cl::CrosspointResult::kBlockedFeedbackLoop) {
        if (out_error) *out_error = "Заблоковано Feedback Loop Guard (самозакільцювання слота)";
        return false;
    }
    return res == cl::CrosspointResult::kOk;
}

bool AudioServerEngine::remove_matrix_crosspoint(int src_slot, int src_ch, int dst_slot, int dst_ch) {
    return matrix_.remove_crosspoint(src_slot, src_ch, dst_slot, dst_ch);
}

std::vector<cl::MatrixCrosspoint> AudioServerEngine::matrix_crosspoints() const {
    return matrix_.crosspoints();
}

std::vector<cl::MatrixSlotConfig> AudioServerEngine::matrix_slots() const {
    return matrix_.slots();
}

std::vector<cl::MidiSlotConfig> AudioServerEngine::midi_slots() const {
    return matrix_.midi_slots();
}

std::vector<cl::MidiCrosspoint> AudioServerEngine::midi_crosspoints() const {
    return matrix_.midi_crosspoints();
}

bool AudioServerEngine::set_midi_crosspoint(int src_slot, int dst_slot, int channel_filter, bool mute) {
    return matrix_.set_midi_crosspoint(src_slot, dst_slot, channel_filter, mute);
}

bool AudioServerEngine::remove_midi_crosspoint(int src_slot, int dst_slot) {
    return matrix_.remove_midi_crosspoint(src_slot, dst_slot);
}

void AudioServerEngine::send_midi_panic() {
    matrix_.send_midi_panic(-1);
}

std::vector<MixerChannel> AudioServerEngine::mixer_channels() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return mixer_channels_;
}

void AudioServerEngine::set_mixer_channel(int ch, const MixerChannel& val) {
    if (ch < 0 || ch >= kMaxServerChannels) return;
    std::string ch_name;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        mixer_channels_[size_t(ch)] = val;
        mixer_channels_[size_t(ch)].gain_db = std::clamp(val.gain_db, -60.0f, 6.0f);
        mixer_channels_[size_t(ch)].pan = std::clamp(val.pan, -1.0f, 1.0f);
        ch_name = mixer_channels_[size_t(ch)].name;
        sync_rt_mixer_atomics_locked(ch);

        patchbay_.set_mute(ch, val.mute);
        patchbay_.set_solo(ch, val.solo);

        cl::PersonalMonitorChannelMix mix;
        mix.gain_db = mixer_channels_[size_t(ch)].gain_db;
        mix.pan = mixer_channels_[size_t(ch)].pan;
        mix.mute = val.mute;
        mix.solo = val.solo;
        local_monitor_bus_.set_channel_mix(ch, mix);
    }
    if (auto mon = get_monitor_server()) {
        mon->set_channel_name(ch, ch_name);
    }
    mark_state_dirty();
}

std::vector<MixerChannel> AudioServerEngine::device_mixer_strips(const std::string& device_id,
                                                                 int channel_count) {
    std::lock_guard<std::mutex> lk(state_mu_);
    auto& strips = device_monitor_strips_[device_id];
    const int want = std::clamp(channel_count, 1, kMaxServerChannels);
    if (int(strips.size()) != want) {
        const DeviceItem* dev = find_device_locked(device_id);
        std::vector<DeviceChannelInfo> infos;
        if (dev) {
            std::vector<std::string> vis;
            infos = resolve_device_channels_locked(*dev, vis);
        }
        strips.resize(size_t(want));
        for (int i = 0; i < want; ++i) {
            if (strips[size_t(i)].name.empty()) {
                strips[size_t(i)].name = (i < int(infos.size())) ? infos[size_t(i)].label
                                                                 : ("Канал " + std::to_string(i + 1));
            }
        }
    }
    return strips;
}

void AudioServerEngine::set_device_mixer_strip(const std::string& device_id, int ch,
                                               const MixerChannel& val) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        auto& strips = device_monitor_strips_[device_id];
        if (ch >= 0 && ch < int(strips.size())) {
            strips[size_t(ch)] = val;
            strips[size_t(ch)].gain_db = std::clamp(val.gain_db, -60.0f, 6.0f);
            strips[size_t(ch)].pan = std::clamp(val.pan, -1.0f, 1.0f);
        }
    }
    mark_state_dirty();
}

void AudioServerEngine::reset_device_mixer_strips(const std::string& device_id) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (auto it = device_monitor_strips_.find(device_id); it != device_monitor_strips_.end()) {
            for (auto& c : it->second) {
                c.gain_db = 0.0f;
                c.pan = 0.0f;
                c.mute = false;
                c.solo = false;
            }
        }
    }
    mark_state_dirty();
}

float AudioServerEngine::master_gain_db() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return master_gain_db_;
}

bool AudioServerEngine::master_mute() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return master_mute_;
}

void AudioServerEngine::set_master_gain_mute(float gain_db, bool mute) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        master_gain_db_ = std::clamp(gain_db, -60.0f, 6.0f);
        master_mute_ = mute;
        auto dsp = local_monitor_bus_.dsp();
        dsp.master_volume_db = master_gain_db_;
        dsp.master_mute = master_mute_;
        local_monitor_bus_.set_dsp(dsp);
        if (settings_.control_sync_enabled) {
            broadcast_control_sync_locked();
        }
    }
    mark_state_dirty();
}

void AudioServerEngine::reset_mixer() {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (int i = 0; i < kMaxServerChannels; ++i) {
            mixer_channels_[size_t(i)].gain_db = 0.0f;
            mixer_channels_[size_t(i)].pan = 0.0f;
            mixer_channels_[size_t(i)].mute = false;
            mixer_channels_[size_t(i)].solo = false;
            cl::PersonalMonitorChannelMix mix{};
            local_monitor_bus_.set_channel_mix(i, mix);
        }
        sync_all_rt_atomics_locked();
        patchbay_.clear_mute_solo();
        master_gain_db_ = 0.0f;
        master_mute_ = false;
        auto dsp = local_monitor_bus_.dsp();
        dsp.master_volume_db = 0.0f;
        dsp.master_mute = false;
        local_monitor_bus_.set_dsp(dsp);
    }
    mark_state_dirty();
}

MonitorDspState AudioServerEngine::monitor_dsp() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return monitor_dsp_;
}

void AudioServerEngine::set_monitor_dsp(const MonitorDspState& dsp) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        monitor_dsp_ = dsp;
        cl::PersonalMonitorDspParams p{};
        p.hpf_enabled = dsp.hpf_enabled;
        p.hpf_hz = std::clamp(dsp.hpf_hz, 20.0f, 250.0f);
        p.eq_enabled = dsp.eq_enabled;
        p.eq_low_db = std::clamp(dsp.eq_low_db, -12.0f, 12.0f);
        p.eq_mid_hz = std::clamp(dsp.eq_mid_hz, 300.0f, 5000.0f);
        p.eq_mid_db = std::clamp(dsp.eq_mid_db, -12.0f, 12.0f);
        p.eq_high_db = std::clamp(dsp.eq_high_db, -12.0f, 12.0f);
        p.comp_enabled = dsp.comp_enabled;
        p.comp_thresh_db = std::clamp(dsp.comp_thresh_db, -40.0f, 0.0f);
        p.comp_ratio = std::clamp(dsp.comp_ratio, 1.0f, 10.0f);
        p.comp_attack_ms = std::clamp(dsp.comp_attack_ms, 0.5f, 50.0f);
        p.comp_release_ms = std::clamp(dsp.comp_release_ms, 10.0f, 500.0f);
        p.comp_makeup_db = std::clamp(dsp.comp_makeup_db, 0.0f, 18.0f);
        p.master_volume_db = master_gain_db_;
        p.master_mute = master_mute_;
        local_monitor_bus_.set_dsp(p);
    }
    mark_state_dirty();
}

void AudioServerEngine::set_monitor_client_mute(int slot, bool muted) {
    if (auto mon = get_monitor_server()) mon->set_client_mute(slot, muted);
}

void AudioServerEngine::set_monitor_client_bitrate(int slot, uint16_t kbps) {
    if (auto mon = get_monitor_server()) mon->set_client_bitrate(slot, kbps);
}

std::vector<LatencyPreset> AudioServerEngine::latency_presets() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return latency_presets_;
}

std::string AudioServerEngine::add_latency_preset(const std::string& name, int latency_ms,
                                                  LatencyMode mode, bool wifi_redundancy) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        LatencyPreset p;
        p.id = gen_id("preset");
        id = p.id;
        p.name = name.empty() ? ("Пресет " + std::to_string(latency_ms) + " мс") : name;
        p.latency_ms = std::clamp(latency_ms, 1, 2000);
        p.mode = mode;
        p.wifi_redundancy = wifi_redundancy;
        latency_presets_.push_back(std::move(p));
    }
    save_state();
    return id;
}

bool AudioServerEngine::remove_latency_preset(const std::string& id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const size_t before = latency_presets_.size();
        latency_presets_.erase(std::remove_if(latency_presets_.begin(), latency_presets_.end(),
                                              [&](const LatencyPreset& p) { return p.id == id; }),
                               latency_presets_.end());
        ok = latency_presets_.size() != before;
    }
    if (ok) save_state();
    return ok;
}

void AudioServerEngine::apply_latency_preset(const std::string& id) {
    ProtocolSettings next;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        next = settings_;
        for (const auto& p : latency_presets_) {
            if (p.id == id) {
                next.buffer_latency_ms = p.latency_ms;
                next.latency_mode = p.mode;
                next.fec_and_wifi_redundancy = p.wifi_redundancy;
                found = true;
                break;
            }
        }
    }
    if (found) apply_settings(next, true);
}

std::vector<RoutingScene> AudioServerEngine::scenes() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return scenes_;
}

std::string AudioServerEngine::save_current_scene(const std::string& name, const std::string& desc,
                                                  const std::string& icon, bool midi_domain) {
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        RoutingScene sc;
        sc.id = gen_id("scene");
        id = sc.id;
        sc.name = name.empty() ? ("Сценарій " + std::to_string(scenes_.size() + 1)) : name;
        sc.description = desc.empty() ? (std::to_string(routes_.size()) + " мережевих зв'язків") : desc;
        sc.icon = icon;
        sc.midi_domain = midi_domain;
        if (midi_domain) {
            for (const auto& r : routes_) {
                if (r.is_midi || r.is_block_link) sc.routes.push_back(r);
            }
            if (desc.empty()) sc.description = std::to_string(sc.routes.size()) + " MIDI-зв'язків";
        } else {
            sc.routes = routes_;
        }
        scenes_.push_back(std::move(sc));
    }
    save_state();
    return id;
}

bool AudioServerEngine::rename_scene(const std::string& id, const std::string& name,
                                     const std::string& desc, const std::string& icon) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& sc : scenes_) {
            if (sc.id == id) {
                if (!name.empty()) sc.name = name;
                sc.description = desc;
                sc.icon = icon;
                ok = true;
                break;
            }
        }
    }
    if (ok) save_state();
    return ok;
}

bool AudioServerEngine::load_scene(const std::string& id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& sc : scenes_) {
            if (sc.id == id) {
                routes_ = sc.routes;
                sync_received_device_badges_locked();
                sync_local_channel_routes_to_matrix_locked();
                rebuild_peer_links_locked();
                ok = true;
                break;
            }
        }
    }
    if (ok) save_state();
    return ok;
}

bool AudioServerEngine::remove_scene(const std::string& id) {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const size_t before = scenes_.size();
        scenes_.erase(std::remove_if(scenes_.begin(), scenes_.end(),
                                     [&](const RoutingScene& s) { return s.id == id; }),
                      scenes_.end());
        ok = scenes_.size() != before;
    }
    if (ok) save_state();
    return ok;
}

void AudioServerEngine::apply_builtin_matrix_preset(int preset_index) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        // Sync UI block routes between host_local and remote blocks to match the 64x64 matrix preset
        std::string remote_id;
        for (const auto& h : hosts_) {
            if (!h.is_local && !h.is_nva_hub) {
                remote_id = h.id;
                break;
            }
        }
        if (!remote_id.empty()) {
            routes_.erase(std::remove_if(routes_.begin(), routes_.end(),
                                         [&](const PatchRoute& r) { return r.is_block_link; }),
                          routes_.end());
            PatchRoute blk;
            blk.id = gen_id("blk");
            blk.is_block_link = true;
            blk.channel_count = 64;
            blk.color_index = next_wire_color_locked();
            if (preset_index == 0) {
                blk.src_host_id = remote_id;
                blk.dst_host_id = "host_local";
                blk.bidirectional = false;
            } else if (preset_index == 1) {
                blk.src_host_id = "host_local";
                blk.dst_host_id = remote_id;
                blk.bidirectional = true;
            } else {
                blk.src_host_id = "host_local";
                blk.dst_host_id = remote_id;
                blk.bidirectional = false;
            }
            routes_.push_back(std::move(blk));
        }
        sync_received_device_badges_locked();
        sync_local_channel_routes_to_matrix_locked();
        rebuild_peer_links_locked();
    }
    matrix_.apply_preset(preset_index, 1, 0, 2);
    mark_state_dirty();
}

bool AudioServerEngine::has_outgoing_route_to_locked(const std::string& dst_host_id) const {
    if (dst_host_id.empty() || dst_host_id == "host_local") return false;
    // Collect hosts reachable directly from host_local (including via NVA Hubs)
    std::set<std::string> reachable_from_local = {"host_local"};
    bool expanded = true;
    while (expanded) {
        expanded = false;
        for (const auto& r : routes_) {
            if (r.mute) continue;
            if (reachable_from_local.count(r.src_host_id) > 0 &&
                reachable_from_local.count(r.dst_host_id) == 0) {
                if (r.dst_host_id == dst_host_id) return true;
                // Propagate transitively through NVA Hubs
                for (const auto& h : hosts_) {
                    if (h.id == r.dst_host_id && h.is_nva_hub && h.enabled) {
                        reachable_from_local.insert(h.id);
                        expanded = true;
                        break;
                    }
                }
            }
            if (r.is_block_link && r.bidirectional &&
                reachable_from_local.count(r.dst_host_id) > 0 &&
                reachable_from_local.count(r.src_host_id) == 0) {
                if (r.src_host_id == dst_host_id) return true;
                for (const auto& h : hosts_) {
                    if (h.id == r.src_host_id && h.is_nva_hub && h.enabled) {
                        reachable_from_local.insert(h.id);
                        expanded = true;
                        break;
                    }
                }
            }
        }
    }
    return false;
}

std::string AudioServerEngine::monitor_device_id_for_matrix_locked(bool& out_is_asio) const {
    out_is_asio = false;
    const std::string& uid = ui_prefs_.active_monitor_output_uid;
    if (uid.empty()) return {};
#if defined(_WIN32)
    // On Windows, libcrosslink_core WasapiSlotBackend::pick_device() matches PKEY_Device_FriendlyName
    // (d.name), and ExternalAsioSlotBackend matches the raw ASIO driver name without " (ASIO)".
    for (const auto& d : os_audio_) {
        if (d.uid == uid || d.name == uid) {
            if (d.is_asio) {
                out_is_asio = true;
                const std::string suffix = " (ASIO)";
                if (d.name.size() > suffix.size() &&
                    d.name.compare(d.name.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    return d.name.substr(0, d.name.size() - suffix.size());
                }
            }
            return d.name;
        }
    }
#endif
    return uid;
}

void AudioServerEngine::rebuild_matrix_slots_locked() {
    matrix_.clear_slots();
    matrix_.set_feedback_guard(settings_.feedback_loop_guard);
    matrix_.set_buffer_size(settings_.matrix_buffer_frames);

    cl::MatrixSlotConfig shm;
    shm.id = 0;
    shm.type = cl::MatrixSlotType::kVirtualBus;
    shm.role = cl::MatrixSlotRole::kDuplex;
    shm.name = "DAW Virtual Bus (64ch)";
    shm.channels = 64;
    shm.buffer_size = settings_.matrix_buffer_frames;
    shm.active = true;
    matrix_.add_slot(shm);

    cl::MatrixSlotConfig net;
    net.id = 1;
    net.type = cl::MatrixSlotType::kNetworkAoip;
    net.role = cl::MatrixSlotRole::kDuplex;
    net.name = "CrossLink AoIP Network";
    net.channels = std::clamp(settings_.stream_channels, 2, 64);
    net.buffer_size = settings_.matrix_buffer_frames;
    net.active = true;
    matrix_.add_slot(net);

    bool mon_is_asio = false;
    const std::string mon_dev_id = monitor_device_id_for_matrix_locked(mon_is_asio);
    cl::MatrixSlotConfig mon;
    mon.id = 2;
    mon.type = mon_is_asio ? cl::MatrixSlotType::kExternalAsio : cl::MatrixSlotType::kSystemAudio;
    mon.role = cl::MatrixSlotRole::kOutput;
    mon.name = "Monitor Out";
    mon.device_id = mon_dev_id;
    mon.channels = 2;
    mon.buffer_size = settings_.matrix_buffer_frames;
    mon.active = false;
    matrix_.add_slot(mon);

    matrix_.clear_midi_slots();
    cl::MidiSlotConfig vmidi;
    vmidi.id = 0;
    vmidi.type = cl::MidiSlotType::kVirtualDawMidi;
    vmidi.name = "CrossLink MIDI (DAW)";
    vmidi.device_name = "CrossLink MIDI";
    vmidi.port_index = 0;
    vmidi.active = true;
    matrix_.add_midi_slot(vmidi);

    cl::MidiSlotConfig ntx;
    ntx.id = 1;
    ntx.type = cl::MidiSlotType::kNetworkMidiTx;
    ntx.name = "CrossLink MIDI2 TX";
    ntx.port_index = 0;
    ntx.active = true;
    matrix_.add_midi_slot(ntx);

    cl::MidiSlotConfig nrx;
    nrx.id = 2;
    nrx.type = cl::MidiSlotType::kNetworkMidiRx;
    nrx.name = "CrossLink MIDI2 RX";
    nrx.port_index = 0;
    nrx.active = true;
    matrix_.add_midi_slot(nrx);

    matrix_.set_midi_sink([this](int /*dst_slot*/, uint8_t st, uint8_t d1, uint8_t d2, uint8_t port,
                                 uint64_t ts_us) {
        if (streaming_paused_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> nlk(net_mu_);
        for (auto& pl : peer_links_) {
            if (pl.sender && pl.active) pl.sender->push_midi(st, d1, d2, port, ts_us);
        }
    });

    matrix_.set_network_io(
        [this](const float* const* planes, uint32_t channels, uint32_t frames) {
            if (streaming_paused_.load(std::memory_order_acquire)) return;
            if (auto mon_srv = get_monitor_server(); mon_srv && mon_srv->is_running()) {
                mon_srv->process_and_send(planes, int(channels), frames);
            }
            std::lock_guard<std::mutex> nlk(net_mu_);
            for (auto& pl : peer_links_) {
                if (!pl.sender || !pl.active) continue;
                for (uint32_t ch = 0; ch < channels; ++ch) {
                    if (planes[ch]) {
                        pl.sender->push_audio_channel(uint16_t(ch), planes[ch], frames,
                                                      cl::AudioFormat2::kFloat32);
                    }
                }
            }
        },
        [this](float* const* planes, uint32_t channels, uint32_t frames) {
            if (streaming_paused_.load(std::memory_order_acquire)) return;
            std::lock_guard<std::mutex> nlk(net_mu_);
            if (aoip_rx_) {
                aoip_rx_->pop_audio_multichannel_planar(planes, channels, frames);
            }
        });
}

void AudioServerEngine::stop_aoip_receiver_unlocked() {
    aoip_rx_stop_.store(true, std::memory_order_release);
    if (aoip_rx_thread_.joinable() && aoip_rx_thread_.get_id() != std::this_thread::get_id()) {
        aoip_rx_thread_.join();
    }
    std::lock_guard<std::mutex> nlk(net_mu_);
    aoip_rx_.reset();
}

void AudioServerEngine::start_aoip_receiver_with_config(const ProtocolSettings& cfg) {
    const uint32_t native_sr = uint32_t(to_native_sample_rate(cfg.sample_rate));
    const uint32_t native_lat = uint32_t(std::clamp(cfg.buffer_latency_ms, 2, 2000));

    cl::AudioReceiverConfig rcfg;
    rcfg.bind_ip = cfg.primary_nic_ip.empty() ? "0.0.0.0" : cfg.primary_nic_ip;
    rcfg.bind_port = cfg.aoip_rx_port;
    rcfg.sample_rate = native_sr;
    rcfg.latency_ms = native_lat;
    rcfg.adaptive_jitter = (cfg.latency_mode == LatencyMode::kAdaptive);

    auto rx = std::make_unique<cl::AudioReceiver>(rcfg);
    if (!rx->init()) {
        rcfg.bind_port = 0;
        rx = std::make_unique<cl::AudioReceiver>(rcfg);
        rx->init();
    }
    rx->audio_matrix().set_adaptive_jitter(cfg.latency_mode == LatencyMode::kAdaptive, 2,
                                           uint32_t(cfg.adaptive_max_ms));
    rx->set_deterministic_playout(
        cfg.deterministic_playout || cfg.clock_sync_mode == ClockSyncMode::kDeterministicPlayout,
        cfg.max_resample_ppm);
    rx->audio_matrix().set_max_resample_ppm(cfg.max_resample_ppm);
    rx->audio_matrix().set_atomic_frame_lock(cfg.atomic_frame_lock);
    rx->audio_matrix().set_underrun_prefill(cfg.underrun_prefill,
                                            uint32_t(cfg.underrun_prefill_pct));
    rx->set_midi_only(cfg.stream_type == StreamTypeMode::kMidiOnly);
    rx->set_control_sync_callback([this](const cl::ControlSyncPayload& cs) {
        handle_incoming_control_sync(cs);
    });
    rx->set_midi_callback([this](const cl::TimedMidiEvent& ev, int32_t) {
        matrix_.inject_midi_event(2, ev.status, ev.data1, ev.data2, ev.media_ts_us);
    });

    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        aoip_rx_ = std::move(rx);
    }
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

std::shared_ptr<cl::PersonalMonitorServer> AudioServerEngine::get_monitor_server() const {
    std::lock_guard<std::mutex> mlk(mon_mu_);
    return monitor_server_;
}

std::shared_ptr<cl::PersonalMonitorServer> AudioServerEngine::swap_monitor_server_locked() {
    std::shared_ptr<cl::PersonalMonitorServer> next_srv;
    if (settings_.monitor_server_enabled) {
        next_srv = std::make_shared<cl::PersonalMonitorServer>(
            uint32_t(to_native_sample_rate(settings_.sample_rate)));
        next_srv->set_studio_name(settings_.studio_broadcast_name);
        for (int i = 0; i < kMaxServerChannels; ++i) {
            next_srv->set_channel_name(i, mixer_channels_[size_t(i)].name);
        }
        next_srv->set_wifi_redundancy(settings_.fec_and_wifi_redundancy, settings_.wifi_stagger_us);
        next_srv->set_multichannel_flow(settings_.monitor_flow_enabled,
                                        uint8_t(settings_.monitor_flow_channels));
        if (!settings_.primary_nic_ip.empty() || !settings_.secondary_nic_ip.empty()) {
            next_srv->set_network_interfaces(settings_.primary_nic_ip, settings_.secondary_nic_ip);
        }
        next_srv->set_primary_link_down(primary_link_down_sim_.load(std::memory_order_acquire));
        const std::string bind_ip = settings_.primary_nic_ip.empty() ? "0.0.0.0" : settings_.primary_nic_ip;
        if (!next_srv->start(settings_.monitor_port, bind_ip, 0)) {
            next_srv->start(0, bind_ip, 0);
        }
    }
    std::shared_ptr<cl::PersonalMonitorServer> old_srv;
    {
        std::lock_guard<std::mutex> mlk(mon_mu_);
        old_srv = std::move(monitor_server_);
        monitor_server_ = std::move(next_srv);
    }
    return old_srv;
}

void AudioServerEngine::restart_discovery_responder(const ProtocolSettings& cfg) {
    std::lock_guard<std::mutex> dlk(disc_mu_);
    if (discovery_responder_) {
        discovery_responder_->stop();
        discovery_responder_.reset();
    }
    auto resp = std::make_unique<cl::AudioDiscoveryResponder>();
    if (!cfg.primary_nic_ip.empty() || !cfg.secondary_nic_ip.empty()) {
        resp->set_network_interfaces(cfg.primary_nic_ip, cfg.secondary_nic_ip);
    }
    resp->set_aoip_provider([this]() {
        std::lock_guard<std::mutex> lk(state_mu_);
        cl::AoipAnnounce a;
        a.enabled = true;
        a.hostname = cl::local_host_name();
        a.audio_driver = settings_.studio_broadcast_name.empty() ? "CrossLink Controller"
                                                                 : settings_.studio_broadcast_name;
        a.driver_connected = true;
        a.channels = uint16_t(std::clamp(settings_.stream_channels, 2, 64));
        const uint16_t actual_rx = bound_aoip_rx_port();
        a.rx_port = actual_rx ? actual_rx : settings_.aoip_rx_port;
        a.tx_port = settings_.aoip_tx_port;
        a.duplex = true;
        return a;
    });
    const uint16_t actual_rx = bound_aoip_rx_port();
    const uint16_t announce_port = actual_rx ? actual_rx : cfg.aoip_rx_port;
    const std::string display = cfg.studio_broadcast_name.empty()
                                    ? ("CrossLink Controller (" + cl::local_device_name() + ")")
                                    : cfg.studio_broadcast_name;
    resp->start(announce_port, display, cfg.discovery_port);
    discovery_responder_ = std::move(resp);
}

void AudioServerEngine::restart_grid_node_locked() {
    std::lock_guard<std::mutex> glk(grid_mu_);
    grid_dsp_server_.reset();
    grid_node_.reset();
    grid_loopback_sw_.reset();

    std::string status;
    grid_native_ok_ = cl::grid::l2_native_backend_available(&status);
    grid_status_msg_ = status;

    if (settings_.transport != TransportProtocol::kGridL2Ethernet) return;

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
    if (!have_adapter) {
        have_adapter = cl::grid::pick_default_l2_adapter(l2_adapters_, chosen);
    }
    if (have_adapter && grid_native_ok_) {
        std::string err;
        tr = cl::grid::create_native_l2_transport(chosen, &err);
        if (!tr) grid_status_msg_ = "L2 fallback (loopback): " + err;
    }
    if (!tr) {
        grid_loopback_sw_ = std::make_shared<cl::grid::L2LoopbackSwitch>();
        cl::grid::MacAddress mac{{{0x02, 0x43, 0x4C, 0x00, 0x00, 0x01}}};
        tr = cl::grid::create_loopback_l2_transport(grid_loopback_sw_, mac);
        if (grid_status_msg_.empty()) {
            grid_status_msg_ = "L2 Loopback Switch (для raw Ethernet потрібні права /dev/bpf або Npcap)";
        }
    }

    cl::grid::GridNodeConfig gcfg;
    gcfg.node_name = "CrossLink Controller L2";
    gcfg.role = cl::grid::GridNodeRole::kStudioHost;
    gcfg.max_channels = cl::grid::kGridMaxChannels;
    gcfg.sample_rate = uint32_t(to_native_sample_rate(settings_.sample_rate));
    gcfg.audio_fmt = settings_.audio_format == AudioFormatMode::kPcm32f
                         ? cl::grid::L2AudioFormat::kFloat32
                         : cl::grid::L2AudioFormat::kPcm24Packed;
    gcfg.vlan = {settings_.grid_vlan_enabled, uint16_t(settings_.grid_vlan_id),
                 uint8_t(settings_.grid_pcp)};
    gcfg.clock_master = settings_.grid_clock_master;
    gcfg.clock_priority = uint8_t(settings_.grid_clock_priority);
    gcfg.is_backup_dsp = settings_.grid_backup_dsp_enabled;

    grid_node_ = std::make_unique<cl::grid::GridNode>(std::move(tr), gcfg);
    grid_node_->broadcast_discovery_probe();
    grid_node_->announce_self();
}

void AudioServerEngine::rebuild_peer_links_locked() {
    std::lock_guard<std::mutex> nlk(net_mu_);
    peer_links_.clear();

    const auto cp = to_crosslink_codec(settings_.audio_format, settings_.bitrate_kbps_per_ch);
    const uint32_t native_sr = uint32_t(to_native_sample_rate(settings_.sample_rate));
    const uint32_t native_lat = uint32_t(std::clamp(settings_.buffer_latency_ms, 2, 2000));
    const bool paused = streaming_paused_.load(std::memory_order_acquire);
    const bool link_down = primary_link_down_sim_.load(std::memory_order_acquire);

    for (const auto& h : hosts_) {
        if (h.is_local || h.is_nva_hub || h.is_mobile_monitor || !h.enabled) continue;
        if (h.ip.empty()) continue;

        cl::AudioSenderConfig scfg;
        scfg.dest_ip = h.ip;
        scfg.dest_port = h.rx_port ? h.rx_port : settings_.aoip_tx_port;
        scfg.bind_ip = settings_.primary_nic_ip;
        scfg.secondary_bind_ip = settings_.secondary_nic_ip;
        scfg.mtu = size_t(settings_.mtu);
        scfg.sample_rate = native_sr;
        scfg.latency_ms = native_lat;

        auto sender = std::make_unique<cl::AudioSender>(scfg);
        if (!sender->init()) continue;
        sender->set_audio_codec_profile(cp);
        sender->set_wifi_redundancy(settings_.fec_and_wifi_redundancy, settings_.wifi_stagger_us);
        sender->set_midi_only(settings_.stream_type == StreamTypeMode::kMidiOnly);
        sender->set_primary_link_down(link_down);
        sender->set_control_sync_callback([this](const cl::ControlSyncPayload& cs) {
            handle_incoming_control_sync(cs);
        });

        const bool routed = has_outgoing_route_to_locked(h.id);
        PeerLink pl;
        pl.host_id = h.id;
        pl.ip = h.ip;
        pl.port = scfg.dest_port;
        pl.sender = std::move(sender);
        pl.audio_routed = routed;
        pl.active = !paused && routed;
        peer_links_.push_back(std::move(pl));
    }
}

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

void AudioServerEngine::simulate_network_spike() {
    spike_ticks_.store(10, std::memory_order_release);
    ProtocolSettings cur = settings();
    const bool uses_ip = protocol_uses_ip(cur.transport);
    const bool protected_on = cur.fec_and_wifi_redundancy || cur.encryption_dtls_enabled;
    std::lock_guard<std::mutex> tlk(tel_mu_);
    sim_lost_bonus_ += uses_ip ? (protected_on ? 2 : 9) : 1;
    if (protected_on && uses_ip) sim_rec_bonus_ += 6;
    if (cur.latency_mode == LatencyMode::kFixed || cur.buffer_latency_ms < 10 || !protected_on) {
        sim_xrun_bonus_ += 1;
        tel_.last_dropout_text = format_local_time_hhmmss();
    }
}

void AudioServerEngine::channel_test_loop() {
    ProtocolSettings cur = settings();
    const uint32_t sr = uint32_t(to_native_sample_rate(cur.sample_rate));
    const int n_ch = std::clamp(cur.stream_channels, 2, 64);
    const uint32_t native_lat = uint32_t(std::clamp(cur.buffer_latency_ms, 2, 2000));

    cl::AudioReceiverConfig rcfg;
    rcfg.bind_ip = "127.0.0.1";
    rcfg.bind_port = 0;
    rcfg.sample_rate = sr;
    rcfg.latency_ms = native_lat;
    rcfg.adaptive_jitter = (cur.latency_mode == LatencyMode::kAdaptive);
    rcfg.ping_interval_us = 100000;

    auto rx = std::make_unique<cl::AudioReceiver>(rcfg);
    if (!rx->init()) {
        test_active_.store(false, std::memory_order_release);
        return;
    }
    rx->audio_matrix().set_adaptive_jitter(cur.latency_mode == LatencyMode::kAdaptive, 2,
                                           uint32_t(cur.adaptive_max_ms));
    rx->set_deterministic_playout(cur.deterministic_playout ||
                                      cur.clock_sync_mode == ClockSyncMode::kDeterministicPlayout,
                                  cur.max_resample_ppm);
    rx->audio_matrix().set_max_resample_ppm(cur.max_resample_ppm);
    rx->audio_matrix().set_atomic_frame_lock(cur.atomic_frame_lock);
    rx->audio_matrix().set_underrun_prefill(cur.underrun_prefill, uint32_t(cur.underrun_prefill_pct));
    rx->set_midi_only(cur.stream_type == StreamTypeMode::kMidiOnly);

    cl::AudioSenderConfig scfg;
    scfg.dest_ip = "127.0.0.1";
    scfg.dest_port = rx->local_port();
    scfg.sample_rate = sr;
    scfg.latency_ms = native_lat;
    scfg.mtu = size_t(cur.mtu);

    auto tx = std::make_unique<cl::AudioSender>(scfg);
    if (!tx->init()) {
        test_active_.store(false, std::memory_order_release);
        return;
    }
    tx->set_audio_codec_profile(to_crosslink_codec(cur.audio_format, cur.bitrate_kbps_per_ch));
    tx->set_wifi_redundancy(cur.fec_and_wifi_redundancy, cur.wifi_stagger_us);
    tx->set_midi_only(cur.stream_type == StreamTypeMode::kMidiOnly);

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
    std::vector<std::vector<float>> tx_planes(size_t(n_ch), std::vector<float>(kBlockFrames, 0.0f));
    std::vector<std::vector<float>> rx_planes(size_t(n_ch), std::vector<float>(kBlockFrames, 0.0f));
    std::vector<float*> rx_ptrs(static_cast<size_t>(n_ch), nullptr);
    std::vector<const float*> rx_cptrs(static_cast<size_t>(n_ch), nullptr);
    for (int c = 0; c < n_ch; ++c) {
        rx_ptrs[size_t(c)] = rx_planes[size_t(c)].data();
        rx_cptrs[size_t(c)] = rx_planes[size_t(c)].data();
    }
    std::vector<float> mon_l(kBlockFrames, 0.0f);
    std::vector<float> mon_r(kBlockFrames, 0.0f);

    std::vector<double> phases(size_t(n_ch), 0.0);
    double env_phase = 0.0;
    uint64_t next_tick = cl::now_us() + period_us;
    uint64_t block_idx = 0;

    while (!test_stop_.load(std::memory_order_acquire)) {
        cl::sleep_until_us(next_tick, [] {});
        const uint64_t now = cl::now_us();
        next_tick += period_us;
        if (next_tick + period_us * 4 < now) next_tick = now + period_us;

        if (streaming_paused_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> tlk(tel_mu_);
            for (int c = 0; c < kMaxServerChannels; ++c) {
                tel_.ch_peak_l[size_t(c)] = std::max(-120.0f, tel_.ch_peak_l[size_t(c)] - 6.0f);
                tel_.ch_peak_r[size_t(c)] = std::max(-120.0f, tel_.ch_peak_r[size_t(c)] - 6.0f);
            }
            tel_.master_peak_l = std::max(-120.0f, tel_.master_peak_l - 6.0f);
            tel_.master_peak_r = std::max(-120.0f, tel_.master_peak_r - 6.0f);
            continue;
        }

        // Zero-contention RT reads: lock-free atomics instead of locking state_mu_ 65x per 5 ms block!
        const int active_ch = std::min(n_ch, std::clamp(rt_stream_channels_.load(std::memory_order_relaxed), 2, 64));
        const auto live_st = StreamTypeMode(rt_stream_type_.load(std::memory_order_relaxed));
        const bool send_audio = (live_st != StreamTypeMode::kMidiOnly);
        const bool send_midi = (live_st != StreamTypeMode::kAudioOnly);

        env_phase += double(kBlockFrames) / double(sr);

        if (send_audio) {
            std::lock_guard<std::mutex> lk(test_mu_);
            if (test_tx_) {
                for (int c = 0; c < active_ch; ++c) {
                    const double freq =
                        110.0 * std::pow(2.0, double(c % 12) / 12.0) * (1.0 + (c / 12) * 0.5);
                    const double mod = 0.35 + 0.45 * std::fabs(std::sin(env_phase * (1.7 + 0.43 * c) + c));
                    const float amp = float(0.18 * mod);
                    const double inc = kTwoPi * freq / double(sr);
                    double ph = phases[size_t(c)];
                    float* dst = tx_planes[size_t(c)].data();
                    for (uint32_t i = 0; i < kBlockFrames; ++i) {
                        dst[i] = amp * float(std::sin(ph));
                        ph += inc;
                        if (ph >= kTwoPi) ph -= kTwoPi;
                    }
                    phases[size_t(c)] = ph;
                    test_tx_->push_audio_channel(uint16_t(c), dst, kBlockFrames,
                                                 cl::AudioFormat2::kFloat32);
                }
                test_tx_->service_control();
                test_frames_pushed_.fetch_add(kBlockFrames, std::memory_order_relaxed);
            }
        }

        if (send_midi && (block_idx % 40 == 0)) {
            std::lock_guard<std::mutex> lk(test_mu_);
            if (test_tx_) {
                const uint8_t note = uint8_t(60 + (block_idx / 40) % 12);
                test_tx_->push_midi(0x90, note, 96, 0, test_tx_->master_us_now());
            }
        }

        {
            std::lock_guard<std::mutex> lk(test_mu_);
            if (test_rx_) {
                test_rx_->pop_audio_multichannel_planar(rx_ptrs.data(), uint32_t(active_ch), kBlockFrames);
            }
        }

        if (auto mon_srv = get_monitor_server(); mon_srv && mon_srv->is_running()) {
            mon_srv->process_and_send(rx_cptrs.data(), active_ch, kBlockFrames);
        }

        local_monitor_bus_.process_block(rx_cptrs.data(), active_ch, mon_l.data(), mon_r.data(),
                                         kBlockFrames);

        float ml = 0.0f, mr = 0.0f;
        for (uint32_t i = 0; i < kBlockFrames; ++i) {
            ml = std::max(ml, std::fabs(mon_l[i]));
            mr = std::max(mr, std::fabs(mon_r[i]));
        }

        std::array<float, kMaxServerChannels> ch_pk_l{};
        std::array<float, kMaxServerChannels> ch_pk_r{};
        ch_pk_l.fill(-120.0f);
        ch_pk_r.fill(-120.0f);
        for (int c = 0; c < active_ch; ++c) {
            float pk = 0.0f;
            const float* p = rx_planes[size_t(c)].data();
            for (uint32_t i = 0; i < kBlockFrames; ++i) pk = std::max(pk, std::fabs(p[i]));
            const float lin_g = rt_mix_gain_lin_[size_t(c)].load(std::memory_order_relaxed);
            const float pan_l = rt_mix_pan_l_[size_t(c)].load(std::memory_order_relaxed);
            const float pan_r = rt_mix_pan_r_[size_t(c)].load(std::memory_order_relaxed);
            ch_pk_l[size_t(c)] = linear_to_dbfs(pk * lin_g * pan_l * 1.414f);
            ch_pk_r[size_t(c)] = linear_to_dbfs(pk * lin_g * pan_r * 1.414f);
        }

        {
            std::lock_guard<std::mutex> tlk(tel_mu_);
            for (int c = 0; c < kMaxServerChannels; ++c) {
                if (c < active_ch) {
                    const float target_l = ch_pk_l[size_t(c)];
                    const float target_r = ch_pk_r[size_t(c)];
                    tel_.ch_peak_l[size_t(c)] =
                        target_l > tel_.ch_peak_l[size_t(c)]
                            ? target_l
                            : std::max(target_l, tel_.ch_peak_l[size_t(c)] - 1.5f);
                    tel_.ch_peak_r[size_t(c)] =
                        target_r > tel_.ch_peak_r[size_t(c)]
                            ? target_r
                            : std::max(target_r, tel_.ch_peak_r[size_t(c)] - 1.5f);
                    tel_.ch_active[size_t(c)] = true;
                } else {
                    tel_.ch_peak_l[size_t(c)] = -120.0f;
                    tel_.ch_peak_r[size_t(c)] = -120.0f;
                    tel_.ch_active[size_t(c)] = false;
                }
            }
            const float dml = linear_to_dbfs(ml);
            const float dmr = linear_to_dbfs(mr);
            tel_.master_peak_l =
                dml > tel_.master_peak_l ? dml : std::max(dml, tel_.master_peak_l - 1.5f);
            tel_.master_peak_r =
                dmr > tel_.master_peak_r ? dmr : std::max(dmr, tel_.master_peak_r - 1.5f);
            tel_.monitor_comp_gr_db = local_monitor_bus_.last_comp_gr_db();
        }
        ++block_idx;
    }

    rx_stop.store(true, std::memory_order_release);
    if (rx_thr.joinable()) rx_thr.join();
    test_active_.store(false, std::memory_order_release);
}

void AudioServerEngine::server_loop() {
    prev_tel_us_ = cl::now_us();
    uint64_t last_grid_poll_us = prev_tel_us_;
    uint64_t last_mon_sync_us = prev_tel_us_;

    while (!stop_req_.load(std::memory_order_acquire)) {
        const uint64_t now = cl::now_us();

        {
            std::lock_guard<std::mutex> nlk(net_mu_);
            for (auto& pl : peer_links_) {
                if (pl.sender) pl.sender->service_control_try();
            }
        }
        process_pending_control_sync();

        if (auto mon_srv = get_monitor_server(); mon_srv && mon_srv->is_running()) {
            mon_srv->poll_control();
            if (now - last_mon_sync_us >= 500000) {
                last_mon_sync_us = now;
                const auto mclients = mon_srv->clients();
                std::lock_guard<std::mutex> slk(state_mu_);
                for (const auto& mc : mclients) {
                    if (!mc.connected) continue;
                    bool found = false;
                    for (auto& h : hosts_) {
                        if (h.is_mobile_monitor && h.monitor_client_slot == mc.slot) {
                            h.name = mc.name.empty() ? ("IEM Client " + std::to_string(mc.slot + 1)) : mc.name;
                            h.ip = mc.address;
                            h.online = true;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        HostNode mh;
                        mh.id = "iem_slot_" + std::to_string(mc.slot);
                        mh.name = mc.name.empty() ? ("IEM Client " + std::to_string(mc.slot + 1)) : mc.name;
                        mh.is_mobile_monitor = true;
                        mh.os = "iOS / Android";
                        mh.ip = mc.address;
                        mh.online = true;
                        mh.enabled = !mc.muted;
                        mh.expanded = false;
                        mh.monitor_client_slot = mc.slot;
                        mh.canvas_x = 796.0f;
                        mh.canvas_y = 32.0f + float(mc.slot * 200);
                        DeviceItem iem;
                        iem.id = "iem_dev_" + std::to_string(mc.slot);
                        iem.name = "Вушний монітор";
                        iem.category = DeviceCategory::kLocalPhysical;
                        iem.icon = DeviceIconKind::kHeadphones;
                        iem.channels = 2;
                        iem.channel_labels = {"Лівий L", "Правий R"};
                        mh.devices.push_back(std::move(iem));
                        hosts_.push_back(std::move(mh));
                    }
                }
            }
        }

        if (now - last_grid_poll_us >= 10000) {
            last_grid_poll_us = now;
            std::lock_guard<std::mutex> glk(grid_mu_);
            if (grid_node_) {
                grid_node_->poll(64);
                if (grid_node_->config().clock_master) {
                    grid_node_->emit_clock_sync(matrix_.frames_mixed());
                }
            }
        }

        if (now - prev_tel_us_ >= 100000) {
            sample_telemetry(now);
        }

        flush_dirty_state_if_due(now, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void AudioServerEngine::sample_telemetry(uint64_t now_us) {
    const double dt_s = std::max(0.01, double(now_us - prev_tel_us_) * 1e-6);
    prev_tel_us_ = now_us;

    ProtocolSettings s;
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        s = settings_;
    }

    const bool paused = streaming_paused_.load(std::memory_order_acquire);
    int spk = spike_ticks_.load(std::memory_order_acquire);
    if (spk > 0) spike_ticks_.fetch_sub(1, std::memory_order_relaxed);
    const double spike_boost = (spk > 0 && !paused) ? (protocol_uses_ip(s.transport) ? 4.8 : 0.8) : 0.0;

    uint64_t tx_bytes = 0, rx_bytes = 0, tx_pkts = 0, rx_pkts = 0;
    uint64_t lost_total = 0, rec_total = 0, xruns_total = 0;
    uint64_t midi_tx = 0, midi_rx = 0, cs_tx = 0, cs_rx = 0, failover_pkts = 0;
    bool dual_nic = false;
    double eff_lat_ms = paused ? 0.0 : double(s.buffer_latency_ms);
    double midi_lat_ms =
        paused ? 0.0 : ((s.stream_type == StreamTypeMode::kMidiOnly) ? 1.5 : double(s.buffer_latency_ms));
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;
    bool clk_synced = false;
    double clk_sigma_us = 0.0;
    double clk_skew_ppm = 0.0;
    bool have_live_stream = false;

    {
        std::lock_guard<std::mutex> tlk(test_mu_);
        if (test_tx_) {
            const auto st = test_tx_->stats();
            tx_bytes += st.audio_bytes_sent;
            tx_pkts += st.audio_packets_sent + st.fec_packets_sent + st.retransmits_sent;
            midi_tx += st.midi_events_sent;
            cs_tx += st.control_sync_tx;
            cs_rx += st.control_sync_rx;
            failover_pkts += st.failover_packets;
            dual_nic = dual_nic || test_tx_->dual_nic_active();
            have_live_stream = !paused;
        }
        if (test_rx_) {
            rx_bytes += test_rx_->audio_bytes_rx();
            rx_pkts += test_rx_->audio_packets_rx();
            const double el = test_rx_->effective_latency_ms();
            if (!paused && el > 0.05) eff_lat_ms = el;
            const auto mds = test_rx_->midi_dejitter_stats();
            if (!paused) midi_lat_ms = mds.playout_delay_ms;
            midi_rx += test_rx_->midi_stats().events_unique;
            cs_tx += test_rx_->control_sync_tx_count();
            cs_rx += test_rx_->control_sync_rx_count();

            const auto& mc = test_rx_->master_clock();
            clk_synced = !paused && mc.synced();
            rtt_ms = paused ? 0.0 : double(mc.last_rtt_us()) * 0.001;
            clk_sigma_us = std::min(9999.0, mc.offset_sigma_us());
            clk_skew_ppm = mc.skew_ppm();

            uint32_t max_jit_us = 0;
            for (uint16_t c = 0; c < uint16_t(std::min(s.stream_channels, 64)); ++c) {
                const auto cst = test_rx_->audio_channel_rx_stats(c);
                lost_total += cst.packets_lost;
                rec_total += cst.fec_recovered + cst.nack_recovered;
                max_jit_us = std::max(max_jit_us, cst.jitter_us);
            }
            jitter_ms = paused ? 0.0 : double(max_jit_us) * 0.001;
            xruns_total += test_rx_->audio_matrix().total_underruns();
        }
    }

    std::array<float, kMaxServerChannels> rx_meter_dbfs{};
    rx_meter_dbfs.fill(-120.0f);
    {
        std::lock_guard<std::mutex> nlk(net_mu_);
        for (const auto& pl : peer_links_) {
            if (!pl.sender) continue;
            const auto st = pl.sender->stats();
            tx_bytes += st.audio_bytes_sent;
            tx_pkts += st.audio_packets_sent + st.fec_packets_sent + st.retransmits_sent;
            midi_tx += st.midi_events_sent;
            cs_tx += st.control_sync_tx;
            cs_rx += st.control_sync_rx;
            failover_pkts += st.failover_packets;
            dual_nic = dual_nic || pl.sender->dual_nic_active();
        }
        if (aoip_rx_) {
            rx_bytes += aoip_rx_->audio_bytes_rx();
            rx_pkts += aoip_rx_->audio_packets_rx();
            midi_rx += aoip_rx_->midi_stats().events_unique;
            cs_tx += aoip_rx_->control_sync_tx_count();
            cs_rx += aoip_rx_->control_sync_rx_count();
            if (!paused) {
                for (int c = 0; c < kMaxServerChannels; ++c) {
                    const auto m = aoip_rx_->audio_matrix().meter(uint16_t(c));
                    if (m.active) rx_meter_dbfs[size_t(c)] = m.level_dbfs;
                }
            }
            if (!have_live_stream && !paused && aoip_rx_->audio_packets_rx() > 0) {
                const double el = aoip_rx_->effective_latency_ms();
                if (el > 0.05) eff_lat_ms = el;
                const auto& mc = aoip_rx_->master_clock();
                clk_synced = mc.synced();
                rtt_ms = double(mc.last_rtt_us()) * 0.001;
                clk_sigma_us = std::min(9999.0, mc.offset_sigma_us());
                clk_skew_ppm = mc.skew_ppm();
                uint32_t max_jit_us = 0;
                for (uint16_t c = 0; c < 64; ++c) {
                    const auto cst = aoip_rx_->audio_channel_rx_stats(c);
                    lost_total += cst.packets_lost;
                    rec_total += cst.fec_recovered + cst.nack_recovered;
                    max_jit_us = std::max(max_jit_us, cst.jitter_us);
                }
                jitter_ms = double(max_jit_us) * 0.001;
                xruns_total += aoip_rx_->audio_matrix().total_underruns();
                have_live_stream = true;
            }
        }
    }

    if (spike_boost > 0.0) {
        eff_lat_ms += spike_boost * 0.6;
        rtt_ms += spike_boost * 0.5;
        jitter_ms += spike_boost * 0.45;
    }

    const auto shm_st = matrix_.slot_status(0);
    xruns_total += shm_st.xruns;

    const uint64_t d_tx = (tx_bytes >= prev_tx_bytes_) ? (tx_bytes - prev_tx_bytes_) : tx_bytes;
    const uint64_t d_rx = (rx_bytes >= prev_rx_bytes_) ? (rx_bytes - prev_rx_bytes_) : rx_bytes;
    const uint64_t total_pkts_now = tx_pkts + rx_pkts;
    const uint64_t d_pkts = (total_pkts_now >= prev_pkts_) ? (total_pkts_now - prev_pkts_) : total_pkts_now;
    prev_tx_bytes_ = tx_bytes;
    prev_rx_bytes_ = rx_bytes;
    prev_pkts_ = total_pkts_now;

    const double tx_mbps = paused ? 0.0 : ((double(d_tx) * 8.0) / (dt_s * 1e6));
    const double rx_mbps = paused ? 0.0 : ((double(d_rx) * 8.0) / (dt_s * 1e6));
    const double tot_mbps = tx_mbps + rx_mbps;
    const uint64_t pps = paused ? 0 : uint64_t(double(d_pkts) / dt_s);

    std::vector<MonitorClientSnapshot> mon_clients;
    uint64_t mon_paced = 0, mon_flow_tx = 0, mon_dup_tx = 0;
    if (auto mon_srv = get_monitor_server()) {
        mon_paced = mon_srv->paced_chunks();
        mon_flow_tx = mon_srv->flow_packets_tx();
        mon_dup_tx = mon_srv->dup_packets_tx();
        for (const auto& c : mon_srv->clients()) {
            MonitorClientSnapshot snap;
            snap.slot = c.slot;
            snap.client_id = c.client_id;
            snap.name = c.name;
            snap.address = c.address;
            snap.bitrate_kbps = c.bitrate_kbps;
            snap.latency_ms = c.latency_ms;
            snap.muted = c.muted;
            snap.connected = c.connected;
            snap.packets_tx = c.packets_tx;
            snap.flow_enabled = c.flow_enabled;
            mon_clients.push_back(std::move(snap));
        }
    }

    bool grid_ok = false;
    bool grid_clk_lock = false;
    std::string grid_msg;
    int grid_peers = 0;
    uint64_t grid_tx = 0, grid_rx = 0;
    std::vector<GridNodeSnapshot> grid_nodes;
    {
        std::lock_guard<std::mutex> glk(grid_mu_);
        grid_ok = grid_native_ok_;
        grid_msg = grid_status_msg_;
        if (grid_node_) {
            const auto dnodes = grid_node_->discovered_nodes();
            grid_peers = int(dnodes.size());
            for (const auto& dn : dnodes) {
                GridNodeSnapshot gs;
                gs.mac = dn.mac.to_string();
                gs.name = dn.name;
                gs.max_channels = dn.max_channels;
                gs.sample_rate = dn.sample_rate;
                gs.cpu_load_pct = dn.cpu_load_pct;
                gs.is_clock_master = dn.is_clock_master;
                gs.is_backup_dsp = dn.is_backup_dsp;
                grid_nodes.push_back(std::move(gs));
            }
            grid_tx = grid_node_->audio_tx_frames();
            grid_rx = grid_node_->audio_rx_frames();
            const auto gcs = grid_node_->clock_status();
            grid_clk_lock = gcs.is_master || gcs.locked;
            if (s.transport == TransportProtocol::kGridL2Ethernet) {
                clk_synced = !paused && grid_clk_lock;
                clk_skew_ppm = gcs.drift_ppm;
            }
        }
    }

    std::lock_guard<std::mutex> tlk(tel_mu_);
    tel_.server_running = running_.load(std::memory_order_acquire) && !paused;
    tel_.streaming_paused = paused;
    tel_.is_native_protocol = is_native_protocol(s.transport);
    tel_.protocol_uses_ip = protocol_uses_ip(s.transport);
    tel_.sample_rate = s.sample_rate;
    tel_.native_sample_rate = to_native_sample_rate(s.sample_rate);
    tel_.target_latency_ms = s.buffer_latency_ms;
    tel_.effective_latency_ms = eff_lat_ms;
    tel_.midi_latency_ms = midi_lat_ms;
    tel_.adaptive_mode = (s.latency_mode == LatencyMode::kAdaptive);
    tel_.codec_short_label = codec_display_name(s.audio_format);
    tel_.simd_info = cl_get_cpu_simd_info();
    tel_.transport_short = transport_short_name(s.transport);

    const uint16_t dport = (s.transport == TransportProtocol::kClapV1Udp)
                               ? s.aoip_tx_port
                               : (s.transport == TransportProtocol::kPersonalMonitorBus
                                      ? s.monitor_port
                                      : protocol_default_port(s.transport));
    if (protocol_uses_ip(s.transport)) {
        tel_.transport_badge = transport_display_name(s.transport) + " · Порт " + std::to_string(dport);
    } else {
        tel_.transport_badge = transport_display_name(s.transport) + " · Direct L2/P2P";
    }

    tel_.tx_mbps = tx_mbps;
    tel_.rx_mbps = rx_mbps;
    tel_.total_mbps = tot_mbps;
    tel_.packets_per_sec = pps;
    tel_.rtt_ms = rtt_ms;
    tel_.jitter_ms = jitter_ms;

    const uint64_t raw_lost = lost_total + sim_lost_bonus_;
    const uint64_t raw_rec = rec_total + sim_rec_bonus_;
    const uint64_t raw_xruns = xruns_total + sim_xrun_bonus_;

    const uint64_t disp_lost = (raw_lost >= counter_base_lost_) ? (raw_lost - counter_base_lost_) : 0;
    const uint64_t disp_rec = (raw_rec >= counter_base_rec_) ? (raw_rec - counter_base_rec_) : 0;
    const uint64_t disp_tot =
        (total_pkts_now >= counter_base_total_) ? (total_pkts_now - counter_base_total_) : 0;
    const uint64_t disp_xruns =
        (raw_xruns >= counter_base_xruns_) ? (raw_xruns - counter_base_xruns_) : 0;

    const bool had_new_dropout = (disp_lost > tel_.packets_lost) || (disp_xruns > tel_.xruns) || (spk == 10);
    if (had_new_dropout) {
        tel_.last_dropout_text = format_local_time_hhmmss();
    }
    tel_.packets_total = disp_tot;
    tel_.packets_lost = disp_lost;
    tel_.packets_recovered = disp_rec;
    tel_.xruns = disp_xruns;
    tel_.loss_pct = (disp_tot + disp_lost > 0)
                        ? (100.0 * double(disp_lost) / double(disp_tot + disp_lost))
                        : 0.0;

    const double ratio = (s.buffer_latency_ms > 0)
                             ? std::clamp(eff_lat_ms / double(s.buffer_latency_ms), 0.0, 1.5)
                             : 1.0;
    tel_.buffer_headroom_pct =
        paused ? 0
               : (have_live_stream ? std::clamp(int(std::lrint(100.0 - std::fabs(1.0 - ratio) * 40.0 -
                                                               spike_boost * 8.0)),
                                                10, 100)
                                   : 100);

    tel_.clock_synced = clk_synced;
    tel_.clock_sigma_us = clk_synced ? std::max(1.0, clk_sigma_us) : 0.0;
    tel_.clock_skew_ppm = clk_skew_ppm;
    tel_.clock_chip_label = clock_mode_display_name(s.clock_sync_mode);

    if (s.transport == TransportProtocol::kGridL2Ethernet) {
        char gbuf[128];
        std::snprintf(gbuf, sizeof(gbuf), "%s · %s · %d вузл. · %d kHz",
                      clk_synced ? "L2 Lock" : "L2 Ready", s.grid_clock_master ? "Master" : "Slave",
                      grid_peers, s.sample_rate / 1000);
        tel_.clock_status_line = gbuf;
    } else if (s.transport == TransportProtocol::kPersonalMonitorBus) {
        char mbuf[128];
        std::snprintf(mbuf, sizeof(mbuf), "UDP %u · Flow %d кан. · %llu чанків",
                      unsigned(s.monitor_port), s.monitor_flow_enabled ? s.monitor_flow_channels : 2,
                      static_cast<unsigned long long>(mon_paced));
        tel_.clock_status_line = mbuf;
    } else {
        char cbuf[128];
        if (clk_synced) {
            std::snprintf(cbuf, sizeof(cbuf), "Master Lock · Skew %+.1f ppm · %d kHz", clk_skew_ppm,
                          s.sample_rate / 1000);
        } else {
            std::snprintf(cbuf, sizeof(cbuf), "%s · %d kHz · UDP %u",
                          paused ? "Потік на паузі" : "Очікування потоку", s.sample_rate / 1000,
                          unsigned(s.aoip_rx_port));
        }
        tel_.clock_status_line = cbuf;
    }

    if (s.fec_and_wifi_redundancy && dual_nic) {
        tel_.protection_chip_label = "FEC + NACK + 1+1 + Dual-NIC";
    } else if (s.fec_and_wifi_redundancy && s.encryption_dtls_enabled) {
        tel_.protection_chip_label = "FEC + 1+1 Wi-Fi + DTLS(План)";
    } else if (s.fec_and_wifi_redundancy) {
        tel_.protection_chip_label = "XOR FEC + NACK + 1+1 Wi-Fi";
    } else if (s.encryption_dtls_enabled) {
        tel_.protection_chip_label = "CRC32C + FEC + DTLS(План)";
    } else {
        tel_.protection_chip_label = "CRC32C + XOR FEC + NACK";
    }

    if (!test_active_.load(std::memory_order_acquire) || paused) {
        for (int c = 0; c < kMaxServerChannels; ++c) {
            const float lvl = paused ? -120.0f : rx_meter_dbfs[size_t(c)];
            tel_.ch_peak_l[size_t(c)] =
                lvl > tel_.ch_peak_l[size_t(c)] ? lvl : std::max(-120.0f, tel_.ch_peak_l[size_t(c)] - 6.0f);
            tel_.ch_peak_r[size_t(c)] = tel_.ch_peak_l[size_t(c)];
            tel_.ch_active[size_t(c)] = (tel_.ch_peak_l[size_t(c)] > -90.0f);
        }
        tel_.master_peak_l = std::max(-120.0f, tel_.master_peak_l - 6.0f);
        tel_.master_peak_r = std::max(-120.0f, tel_.master_peak_r - 6.0f);
    }

    tel_.hist_mbps[size_t(tel_.hist_head)] = float(tot_mbps);
    tel_.hist_latency_ms[size_t(tel_.hist_head)] = float(eff_lat_ms);
    tel_.hist_dropout[size_t(tel_.hist_head)] = had_new_dropout ? 1 : 0;
    tel_.hist_head = (tel_.hist_head + 1) % kTelemetryHistorySize;
    if (tel_.hist_count < kTelemetryHistorySize) ++tel_.hist_count;

    tel_.channel_test_active = test_active_.load(std::memory_order_acquire);
    if (tel_.channel_test_active) {
        char tbuf[128];
        std::snprintf(tbuf, sizeof(tbuf), "Активний loopback (%d кан., %s, %d kHz)",
                      s.stream_channels, tel_.codec_short_label.c_str(), s.sample_rate / 1000);
        tel_.channel_test_status = tbuf;
    } else {
        tel_.channel_test_status.clear();
    }

    tel_.monitor_clients = std::move(mon_clients);
    tel_.monitor_paced_chunks = mon_paced;
    tel_.monitor_flow_pkts_tx = mon_flow_tx;
    tel_.monitor_dup_pkts_tx = mon_dup_tx;
    tel_.grid_native_available = grid_ok;
    tel_.grid_status_text = grid_msg;
    tel_.grid_discovered_nodes = grid_peers;
    tel_.grid_clock_locked = grid_clk_lock;
    tel_.grid_tx_frames = grid_tx;
    tel_.grid_rx_frames = grid_rx;
    tel_.grid_nodes = std::move(grid_nodes);
    tel_.midi_tx_events = midi_tx;
    tel_.midi_rx_events = midi_rx;
    tel_.control_sync_tx = cs_tx;
    tel_.control_sync_rx = cs_rx;
    tel_.dual_nic_failover_pkts = failover_pkts;
    tel_.dual_nic_active = dual_nic;
    tel_.primary_link_down_sim = primary_link_down_sim_.load(std::memory_order_acquire);
    tel_.shm_driver_connected = shm_st.connected;
    tel_.shm_driver_name = shm_st.status_text;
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
    tel_.last_dropout_text = "Не зафіксовано";
    tel_.hist_dropout.fill(0);
}

uint16_t AudioServerEngine::bound_aoip_rx_port() const {
    std::lock_guard<std::mutex> nlk(net_mu_);
    return aoip_rx_ ? aoip_rx_->local_port() : 0;
}

uint16_t AudioServerEngine::bound_monitor_port() const {
    if (auto mon = get_monitor_server()) return mon->bound_port();
    return 0;
}

size_t AudioServerEngine::active_peer_link_count() const {
    std::lock_guard<std::mutex> nlk(net_mu_);
    size_t n = 0;
    for (const auto& pl : peer_links_) {
        if (pl.sender && pl.active) ++n;
    }
    return n;
}

void AudioServerEngine::push_network_audio_to_peers(const float* const* planes, uint32_t channels,
                                                    uint32_t frames) {
    if (!planes || channels == 0 || frames == 0) return;
    if (streaming_paused_.load(std::memory_order_acquire)) return;
    if (auto mon_srv = get_monitor_server(); mon_srv && mon_srv->is_running()) {
        mon_srv->process_and_send(planes, int(channels), frames);
    }
    std::lock_guard<std::mutex> nlk(net_mu_);
    for (auto& pl : peer_links_) {
        if (!pl.sender || !pl.active) continue;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            if (planes[ch]) {
                pl.sender->push_audio_channel(uint16_t(ch), planes[ch], frames,
                                              cl::AudioFormat2::kFloat32);
            }
        }
    }
}

void AudioServerEngine::push_network_midi_to_peers(uint8_t status, uint8_t d1, uint8_t d2, uint8_t port) {
    if (streaming_paused_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> nlk(net_mu_);
    for (auto& pl : peer_links_) {
        if (pl.sender && pl.active) {
            pl.sender->push_midi(status, d1, d2, port, pl.sender->master_us_now());
        }
    }
}

void AudioServerEngine::sync_rt_mixer_atomics_locked(int ch) {
    if (ch < 0 || ch >= kMaxServerChannels) return;
    const auto& mc = mixer_channels_[size_t(ch)];
    const float lin_g = mc.mute ? 0.0f : std::pow(10.0f, mc.gain_db / 20.0f);
    const float pan_l = std::cos((mc.pan + 1.0f) * 0.25f * 3.14159265f);
    const float pan_r = std::sin((mc.pan + 1.0f) * 0.25f * 3.14159265f);
    rt_mix_gain_lin_[size_t(ch)].store(lin_g, std::memory_order_relaxed);
    rt_mix_pan_l_[size_t(ch)].store(pan_l, std::memory_order_relaxed);
    rt_mix_pan_r_[size_t(ch)].store(pan_r, std::memory_order_relaxed);
}

void AudioServerEngine::sync_all_rt_atomics_locked() {
    rt_stream_channels_.store(std::clamp(settings_.stream_channels, 2, 64), std::memory_order_relaxed);
    rt_stream_type_.store(int(settings_.stream_type), std::memory_order_relaxed);
    for (int ch = 0; ch < kMaxServerChannels; ++ch) {
        sync_rt_mixer_atomics_locked(ch);
    }
}

void AudioServerEngine::mark_state_dirty() {
    state_dirty_us_.store(cl::now_us(), std::memory_order_relaxed);
    state_dirty_.store(true, std::memory_order_release);
}

void AudioServerEngine::flush_dirty_state_if_due(uint64_t now_us, bool force) {
    if (!state_dirty_.load(std::memory_order_acquire)) return;
    constexpr uint64_t kDebounceUs = 400000;  // 400 ms after last UI mutation
    const uint64_t since = state_dirty_us_.load(std::memory_order_relaxed);
    if (!force && now_us >= since && (now_us - since) < kDebounceUs) return;
    if (state_dirty_.exchange(false, std::memory_order_acq_rel)) {
        export_state_to(state_path_);
    }
}

void AudioServerEngine::flush_pending_state() {
    flush_dirty_state_if_due(cl::now_us(), true);
}

bool AudioServerEngine::save_state() {
    state_dirty_.store(false, std::memory_order_release);
    return export_state_to(state_path_);
}

bool AudioServerEngine::export_state_to(const std::filesystem::path& path) {
    PersistedState ps;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        ps.settings = settings_;
        ps.ui = ui_prefs_;
        ps.routes = routes_;
        ps.mixer_channels = mixer_channels_;
        ps.device_monitor_strips = device_monitor_strips_;
        ps.master_gain_db = master_gain_db_;
        ps.master_mute = master_mute_;
        ps.monitor_dsp = monitor_dsp_;
        ps.latency_presets = latency_presets_;
        ps.scenes = scenes_;
        for (const auto& h : hosts_) {
            if (h.is_local) {
                for (const auto& d : h.devices) {
                    if (d.category == DeviceCategory::kCombined ||
                        d.category == DeviceCategory::kVirtual ||
                        d.id.rfind("loc_dev_", 0) == 0) {
                        ps.local_custom_devices.push_back(d);
                    } else if (!d.channel_routes.empty()) {
                        ps.local_device_routes[d.id] = d.channel_routes;
                    }
                }
            } else if (!h.is_mobile_monitor || h.is_manual) {
                ps.custom_hosts.push_back(h);
            }
        }
    }
    return save_persisted_state(path, ps);
}

bool AudioServerEngine::import_state_from(const std::filesystem::path& path) {
    PersistedState ps;
    if (!load_persisted_state(path, ps)) return false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        ui_prefs_ = ps.ui;
        if (!ps.mixer_channels.empty()) {
            for (size_t i = 0; i < std::min(mixer_channels_.size(), ps.mixer_channels.size()); ++i) {
                mixer_channels_[i] = ps.mixer_channels[i];
            }
        }
        device_monitor_strips_ = ps.device_monitor_strips;
        master_gain_db_ = ps.master_gain_db;
        master_mute_ = ps.master_mute;
        monitor_dsp_ = ps.monitor_dsp;
        if (!ps.latency_presets.empty()) latency_presets_ = ps.latency_presets;
        scenes_ = ps.scenes;
        init_default_topology_locked();
        for (const auto& d : ps.local_custom_devices) hosts_[0].devices.push_back(d);
        for (auto& d : hosts_[0].devices) {
            if (auto it = ps.local_device_routes.find(d.id); it != ps.local_device_routes.end()) {
                d.channel_routes = it->second;
            }
        }
        if (!ps.custom_hosts.empty()) {
            hosts_.erase(hosts_.begin() + 1, hosts_.end());
            for (const auto& ch : ps.custom_hosts) hosts_.push_back(ch);
        }
        routes_ = ps.routes;
        sync_received_device_badges_locked();
        sync_local_channel_routes_to_matrix_locked();
        sync_all_rt_atomics_locked();
    }
    apply_settings(ps.settings, true);
    save_state();
    return true;
}

}  // namespace cls
