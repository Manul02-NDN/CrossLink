/*
 * crosslink_node - headless CrossLink (same engine as CrossLink Studio UI).
 *
 *   crosslink_node --mode tx|rx|duplex [--peer IP[:PORT]] [--port N] [--ch 2..256] [--rate 48000|96000] [--bits 16|24]
 *                  [--quality L0|L1|L2|L3|adaptive] [--transport eth|wifi|jumbo] [--fec off|raid6|cauchy12|cauchy25|cauchy33|ghost]
 *                  [--buffer locked|adaptive] [--buffer-ms 2..20] [--asrc auto|bypass] [--tx-threads 1..4] [--rx-threads 1..4]
 *                  [--av-delay-ms 0..500] [--source gen|virtual|device|loopback] [--sink virtual|device|none]
 *                  [--signal silence|sine|mix|chid] [--device NAME] [--backend asio|wasapi-shared|wasapi-exclusive]
 *                  [--device-ch N] [--nic IP] [--nic2 IP] [--peer2 IP] [--name NAME] [--preset FILE.clnk]
 *                  [--frame 32|48|96|192] [--prewarm-ms 1..1000] [--shm-name NAME (e.g. CrossLink_DAW_Direct)]
 *                  [--duration S] [--auto-calibrate] [--tx-blackout START_MS:LEN_MS] [--timeline-lock 0|1] [--discover S] [--log-ms N]
 *
 * Prints one CL_STAT line per --log-ms (default 1000) and a CL_SUMMARY line at the end.
 */
#include "cl_engine.hpp"
#include "cl_fabric_agent.hpp"
#include "cl_preset.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

using namespace crosslink;

namespace {
std::atomic<bool> g_stop{false};
void on_sig(int) { g_stop.store(true); }

bool eq(const char *a, const char *b) { return std::strcmp(a, b) == 0; }

int usage() {
    std::fprintf(stderr, "usage: crosslink_node --mode tx|rx|duplex [options] (see the header of src/app/node_main.cpp)\n");
    return 2;
}
} /* namespace */

int main(int argc, char **argv) {
    EngineConfig c{};
    c.sink = AudioSink::None;
    bool calib = false;
    bool fabric_agent_only = false;
    std::string fabric_server_ip;
    double discover_s = 0.0;
    int log_ms = 1000;
    uint32_t midi_test_n = 0u;
    uint32_t midi_bridge_send_n = 0u;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if (eq(a, "--mode")) { const char *v = next(); c.mode = eq(v, "rx") ? Mode::RX : (eq(v, "duplex") ? Mode::Duplex : Mode::TX); }
        else if (eq(a, "--peer")) {
            std::string v = next();
            const size_t colon = v.find(':');
            if (colon != std::string::npos) { c.peer_port = static_cast<uint16_t>(std::atoi(v.c_str() + colon + 1)); v.resize(colon); }
            c.peer_ip = v;
        }
        else if (eq(a, "--port") || eq(a, "--rx-port")) c.listen_port = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--tx-port")) c.peer_port = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--direct-stagebox")) c.direct_stagebox = std::atoi(next()) != 0;
        else if (eq(a, "--broadcast-tap")) c.enable_broadcast_tap = std::atoi(next()) != 0;
        else if (eq(a, "--legacy-mirror")) c.enable_legacy_mirror = std::atoi(next()) != 0;
        else if (eq(a, "--daw-direct-slot")) c.enable_daw_direct_slot = std::atoi(next()) != 0;
        else if (eq(a, "--midi-test")) midi_test_n = static_cast<uint32_t>(std::max(0, std::atoi(next())));
        else if (eq(a, "--cspl2-sync")) c.cspl2_sync = std::atoi(next()) != 0;
        else if (eq(a, "--cspl2-port")) c.cspl2_port = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--midi-bridge")) c.midi_bridge = std::atoi(next()) != 0;
        else if (eq(a, "--midi-port-in")) { c.midi_port_in = next(); c.midi_bridge = true; }
        else if (eq(a, "--midi-port-out")) { c.midi_port_out = next(); c.midi_bridge = true; }
        else if (eq(a, "--midi-stagebox-ip")) { c.midi_stagebox_ip = next(); c.midi_bridge = true; }
        else if (eq(a, "--midi-mode")) { const char *v = next(); c.midi_mode = eq(v, "audio-synced") ? MidiBridgeMode::AudioSynced : MidiBridgeMode::Direct; c.midi_bridge = true; }
        else if (eq(a, "--midi-multicast")) { c.midi_multicast = std::atoi(next()) != 0; c.midi_bridge = true; }
        else if (eq(a, "--midi-hmac")) c.midi_require_hmac = std::atoi(next()) != 0;
        else if (eq(a, "--midi-bridge-send")) { midi_bridge_send_n = static_cast<uint32_t>(std::max(0, std::atoi(next()))); c.midi_bridge = true; }
        else if (eq(a, "--iem-bus")) c.iem_bus = static_cast<uint8_t>(std::clamp(std::atoi(next()), 0, 16));
        else if (eq(a, "--iem-port")) c.iem_port = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--tandem-key-hex")) c.tandem_key_hex = next();
        else if (eq(a, "--ch")) c.channels = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--rate")) c.sample_rate = static_cast<uint32_t>(std::atoi(next()));
        else if (eq(a, "--bits")) c.bit_depth = static_cast<uint8_t>(std::atoi(next()));
        else if (eq(a, "--quality")) {
            const char *v = next();
            c.quality = eq(v, "adaptive") ? Quality::Adaptive : (eq(v, "L1") ? Quality::L1 : (eq(v, "L2") ? Quality::L2 : (eq(v, "L3") ? Quality::L3 : Quality::L0)));
        }
        else if (eq(a, "--transport")) { const char *v = next(); c.transport = eq(v, "wifi") ? Transport::WiFi1200 : (eq(v, "jumbo") ? Transport::Jumbo8900 : Transport::Eth1472); }
        else if (eq(a, "--fec")) {
            const char *v = next();
            c.fec = eq(v, "off") ? Fec::Off : eq(v, "cauchy12") ? Fec::Cauchy12 : eq(v, "cauchy25") ? Fec::Cauchy25 : eq(v, "cauchy33") ? Fec::Cauchy33 : eq(v, "ghost") ? Fec::Ghost : Fec::Raid6;
        }
        else if (eq(a, "--buffer")) c.buffer = eq(next(), "adaptive") ? BufferMode::Adaptive : BufferMode::Locked;
        else if (eq(a, "--buffer-ms")) c.buffer_ms = std::atof(next());
        else if (eq(a, "--asrc")) c.asrc = eq(next(), "bypass") ? AsrcMode::Bypass : AsrcMode::AutoPll;
        else if (eq(a, "--tx-threads")) c.tx_threads = static_cast<uint8_t>(std::atoi(next()));
        else if (eq(a, "--rx-threads")) c.rx_threads = static_cast<uint8_t>(std::atoi(next()));
        else if (eq(a, "--av-delay-ms")) c.av_delay_ms = static_cast<uint32_t>(std::atoi(next()));
        else if (eq(a, "--source")) {
            const char *v = next();
            c.source = eq(v, "virtual") ? AudioSource::VirtualDriver : eq(v, "device") ? AudioSource::Physical : eq(v, "loopback") ? AudioSource::Loopback : AudioSource::TestGenerator;
        }
        else if (eq(a, "--sink")) { const char *v = next(); c.sink = eq(v, "virtual") ? AudioSink::VirtualDriver : eq(v, "device") ? AudioSink::Physical : AudioSink::None; }
        else if (eq(a, "--signal")) {
            const char *v = next();
            c.test_signal = eq(v, "silence") ? TestSignal::Silence : eq(v, "sine") ? TestSignal::Sine1k : eq(v, "chid") ? TestSignal::ChannelIdImpulse : TestSignal::StudioHarmonicMix;
        }
        else if (eq(a, "--device")) c.physical_device = next();
        else if (eq(a, "--backend")) c.physical_backend = next();
        else if (eq(a, "--device-ch")) c.physical_channels = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--nic")) c.primary_nic = next();
        else if (eq(a, "--nic2")) c.secondary_nic = next();
        else if (eq(a, "--peer2")) c.peer_ip_b = next();
        else if (eq(a, "--name")) c.node_name = next();
        else if (eq(a, "--frame")) c.frame_samples = static_cast<uint16_t>(std::atoi(next()));
        else if (eq(a, "--prewarm-ms")) c.prewarm_ms = static_cast<uint32_t>(std::atoi(next()));
        else if (eq(a, "--shm-name")) c.shm_name = next();
        else if (eq(a, "--duration")) c.duration_s = static_cast<uint32_t>(std::atoi(next()));
        else if (eq(a, "--auto-calibrate")) calib = true;
        else if (eq(a, "--fabric-agent")) fabric_agent_only = true;
        else if (eq(a, "--fabric-server")) fabric_server_ip = next();
        else if (eq(a, "--discover")) discover_s = std::atof(next());
        else if (eq(a, "--log-ms")) log_ms = std::max(100, std::atoi(next()));
        else if (eq(a, "--timeline-lock")) c.timeline_lock = std::atoi(next()) != 0;
        else if (eq(a, "--tx-blackout")) {
            const char *v = next();
            unsigned s0 = 0, len = 0;
            if (std::sscanf(v, "%u:%u", &s0, &len) == 2) { c.tx_blackout_start_ms = s0; c.tx_blackout_ms = len; }
        }
        else if (eq(a, "--preset")) {
            PatchMap tx{}, rx{};
            std::string err;
            if (!preset_load(next(), c, tx, rx, err)) { std::fprintf(stderr, "preset: %s\n", err.c_str()); return 2; }
        }
        else if (eq(a, "-h") || eq(a, "--help")) return usage();
        else { std::fprintf(stderr, "unknown option %s\n", a); return usage(); }
    }
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);
    sanitize(c);

    if (fabric_agent_only) {
        FabricDiscoveryAgent agent;
        agent.start(c.node_name, fabric_server_ip);
        const auto t_start = std::chrono::steady_clock::now();
        const auto t_lim = c.duration_s > 0u
            ? t_start + std::chrono::seconds(c.duration_s)
            : std::chrono::steady_clock::time_point::max();
        std::printf("CL_FABRIC_AGENT_START node=%s server_hint=%s\n",
                    agent.status().node_id.c_str(),
                    fabric_server_ip.empty() ? "auto-mcast" : fabric_server_ip.c_str());
        std::fflush(stdout);
        while (!g_stop.load() && std::chrono::steady_clock::now() < t_lim) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        const auto st = agent.status();
        std::printf("CL_FABRIC_AGENT_STOP node=%s ip=%s server=%s devs=%u beacons_rx=%llu inv_tx=%llu hotplug=%llu\n",
                    st.node_id.c_str(), st.local_ip.c_str(), st.server_ip.c_str(), st.device_count,
                    static_cast<unsigned long long>(st.beacons_rx),
                    static_cast<unsigned long long>(st.inventories_tx),
                    static_cast<unsigned long long>(st.hotplug_events));
        agent.stop();
        return 0;
    }

    Engine e;
    if (discover_s > 0.0) {
        /* discovery only: run the engine idle (RX on a scratch port) and list the beacons heard */
        EngineConfig d = c;
        d.mode = Mode::RX;
        d.sink = AudioSink::None;
        if (!e.start(d)) { std::fprintf(stderr, "CL_ERROR %s\n", e.status().message); return 1; }
        const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(discover_s * 1000.0));
        while (std::chrono::steady_clock::now() < t_end && !g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto peers = e.peers();
        for (const auto &p : peers)
            std::printf("CL_PEER name=%s ip=%s port=%u mode=%s ch=%u\n", p.name.c_str(), p.ip.c_str(), p.port,
                        p.mode == 0u ? "TX" : (p.mode == 1u ? "RX" : "DUPLEX"), p.channels);
        std::printf("CL_DISCOVERY peers=%zu\n", peers.size());
        e.stop();
        return 0;
    }
    if (!e.start(c)) { std::fprintf(stderr, "CL_ERROR %s\n", e.status().message); return 1; }
    if (calib) e.request_auto_calibrate();
    std::printf("CL_START mode=%s ch=%u rate=%u bits=%u quality=%d transport=%d fec=%d buffer=%s %.1f ms asrc=%s source=%d sink=%d peer=%s:%u port=%u\n",
                c.mode == Mode::TX ? "TX" : (c.mode == Mode::RX ? "RX" : "DUPLEX"), c.channels, c.sample_rate, c.bit_depth, static_cast<int>(c.quality),
                static_cast<int>(c.transport), static_cast<int>(c.fec), c.buffer == BufferMode::Locked ? "LOCKED" : "ADAPTIVE", c.buffer_ms,
                c.asrc == AsrcMode::Bypass ? "bypass" : "auto", static_cast<int>(c.source), static_cast<int>(c.sink), c.peer_ip.c_str(), c.peer_port, c.listen_port);
    std::fflush(stdout);
    const auto t0 = std::chrono::steady_clock::now();
    auto next = t0 + std::chrono::milliseconds(log_ms);
    const auto t_end = c.duration_s > 0u ? t0 + std::chrono::seconds(c.duration_s) + std::chrono::milliseconds(300) : std::chrono::steady_clock::time_point::max();
    double cpu_sum = 0.0, ram_max = 0.0;
    int cpu_n = 0;
    EngineStatus s{};
    bool device_printed = false;
    uint32_t midi_sent = 0u, midi_rcvd = 0u, midi_order_err = 0u;
    uint32_t mb_sent = 0u, mb_rcvd = 0u;
    ulac::midi::UlacMidiEvent midi_ev[64]{};
    std::thread midi_worker, mb_worker;
    std::atomic<bool> midi_stop{false};
    if (c.midi_bridge && (midi_bridge_send_n > 0u || c.duration_s > 0u)) {
        mb_worker = std::thread([&]() {
            for (int w = 0; w < 60 && !g_stop.load() && !midi_stop.load(); ++w)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ulac::midi::UlacMidiEvent bev[64]{};
            while (!g_stop.load() && !midi_stop.load()) {
                if (mb_sent < midi_bridge_send_n) {
                    const uint8_t note = static_cast<uint8_t>(36u + (mb_sent % 48u));
                    const bool is_off = ((mb_sent & 1u) != 0u);
                    const uint8_t st_b = is_off ? 0x80u : 0x90u;
                    const uint8_t n_b  = static_cast<uint8_t>(36u + ((mb_sent / 2u) % 48u));
                    const uint8_t vel  = is_off ? 0u : 100u;
                    if (e.send_bridge_midi(st_b, n_b, vel, 0u, 0u)) ++mb_sent;
                    (void)note;
                }
                mb_rcvd += static_cast<uint32_t>(e.poll_bridge_midi(bev, 64u));
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
        });
    }
    if (midi_test_n > 0u) {
        midi_worker = std::thread([&]() {
            /* Wait 1.5 s for both peers to be up before injecting deterministic MIDI2 burst */
            for (int w = 0; w < 150 && !g_stop.load() && !midi_stop.load(); ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            while (!g_stop.load() && !midi_stop.load()) {
                if (c.tx_active() && midi_sent < midi_test_n) {
                    const uint8_t note = static_cast<uint8_t>(24u + (midi_sent % 84u));
                    const uint8_t vel  = static_cast<uint8_t>(1u + (midi_sent % 127u));
                    const uint8_t port = static_cast<uint8_t>(midi_sent & 3u);
                    if (e.send_midi(0x90u, note, vel, port, 0u)) ++midi_sent;
                }
                const size_t got = e.poll_midi(midi_ev, 64u);
                for (size_t k = 0u; k < got; ++k) {
                    const uint8_t exp_note = static_cast<uint8_t>(24u + (midi_rcvd % 84u));
                    const uint8_t exp_vel  = static_cast<uint8_t>(1u + (midi_rcvd % 127u));
                    const uint8_t exp_port = static_cast<uint8_t>(midi_rcvd & 3u);
                    if (midi_ev[k].status != 0x90u || midi_ev[k].data1 != exp_note ||
                        midi_ev[k].data2 != exp_vel || midi_ev[k].port_index != exp_port) {
                        ++midi_order_err;
                    }
                    ++midi_rcvd;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
    }
    while (!g_stop.load() && std::chrono::steady_clock::now() < t_end) {
        std::this_thread::sleep_until(next);
        next += std::chrono::milliseconds(log_ms);
        s = e.status();
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (t > 2.0) { cpu_sum += s.cpu_pct; ++cpu_n; }
        if (s.ram_mb > ram_max) ram_max = s.ram_mb;
        if (s.device_info[0] != 0 && !device_printed) { std::printf("CL_DEVICE %s\n", s.device_info); device_printed = true; }
        std::printf("CL_STAT t=%.1f state=\"%s\" tx_frames=%llu tx_pkts=%llu tx_mbps=%.2f rx_frames=%llu complete=%llu exact=%llu mismatch=%llu max_err=%d healed=%llu plc=%llu raw_lost=%llu "
                    "underruns=%llu overruns=%llu link_gaps=%llu rx_mbps=%.2f pkt_s=%.0f fill=%.2f/%.2f/%.2f ms pll=%+.3f ppm%s tx_servo=%+.2f ppm src_min=%.2f ms sink_servo=%+.2f ppm sink_min=%.2f ms trimmed=%llu align_skips=%llu tl_relocks=%llu tl_fallbacks=%llu tl_delta=%lld late_sends=%llu rtt=%.0f us drv=%d bus=%s dev_ppm=%+.3f xruns=%llu cpu=%.2f%% ram=%.1f MB msg=\"%s\"\n",
                    t, state_name(s.state), static_cast<unsigned long long>(s.tx_frames), static_cast<unsigned long long>(s.tx_packets), s.tx_wire_mbps,
                    static_cast<unsigned long long>(s.rx_frames), static_cast<unsigned long long>(s.rx_complete), static_cast<unsigned long long>(s.rx_exact),
                    static_cast<unsigned long long>(s.rx_mismatch), s.rx_max_err, static_cast<unsigned long long>(s.rx_healed), static_cast<unsigned long long>(s.rx_plc_frames),
                    static_cast<unsigned long long>(s.rx_raw_lost), static_cast<unsigned long long>(s.rx_underruns), static_cast<unsigned long long>(s.rx_overruns),
                    static_cast<unsigned long long>(s.rx_link_gaps), s.rx_wire_mbps, s.rx_pkt_s, s.fill_min_ms, s.fill_cur_ms, s.fill_target_ms, s.pll_ppm, s.pll_active ? "" : "(bypass)",
                    s.tx_servo_ppm, s.tx_src_fill_min_ms, s.rx_sink_servo_ppm, s.rx_sink_fill_min_ms,
                    static_cast<unsigned long long>(s.tx_src_trimmed), static_cast<unsigned long long>(s.rx_sink_align_skips), static_cast<unsigned long long>(s.rx_tl_relocks), static_cast<unsigned long long>(s.rx_tl_fallbacks), static_cast<long long>(s.rx_tl_last_delta), static_cast<unsigned long long>(s.tx_late_sends), s.rtt_us, s.driver_ready ? 1 : 0, s.bus_name[0] != '\0' ? s.bus_name : "none", s.device_clock_ppm, static_cast<unsigned long long>(s.xruns), s.cpu_pct, s.ram_mb, s.message);
        std::fflush(stdout);
    }
    midi_stop.store(true);
    if (midi_worker.joinable()) midi_worker.join();
    if (mb_worker.joinable()) mb_worker.join();
    while (const size_t got = e.poll_bridge_midi(midi_ev, 64u)) mb_rcvd += static_cast<uint32_t>(got);
    /* Final MIDI drain */
    if (midi_test_n > 0u) {
        while (const size_t got = e.poll_midi(midi_ev, 64u)) {
            for (size_t k = 0u; k < got; ++k) {
                const uint8_t exp_note = static_cast<uint8_t>(24u + (midi_rcvd % 84u));
                const uint8_t exp_vel  = static_cast<uint8_t>(1u + (midi_rcvd % 127u));
                const uint8_t exp_port = static_cast<uint8_t>(midi_rcvd & 3u);
                if (midi_ev[k].status != 0x90u || midi_ev[k].data1 != exp_note ||
                    midi_ev[k].data2 != exp_vel || midi_ev[k].port_index != exp_port) {
                    ++midi_order_err;
                }
                ++midi_rcvd;
            }
        }
    }
    s = e.status();
    e.stop();
    if (midi_test_n > 0u) {
        std::printf("CL_MIDI2 target=%u sent=%u rcvd=%u order_err=%u dedup=%llu auth_fail=%llu\n",
                    midi_test_n, midi_sent, midi_rcvd, midi_order_err,
                    static_cast<unsigned long long>(s.midi_rx_dedup),
                    static_cast<unsigned long long>(s.midi_auth_failures));
    }
    if (c.midi_bridge) {
        std::printf("CL_MIDI_BRIDGE mode=%s hmac=%d online=%d sub_acks=%llu tx_ev=%llu tx_pkt=%llu rx_ev=%llu rx_pkt=%llu dedup=%llu auth_fail=%llu polled=%u\n",
                    c.midi_mode == MidiBridgeMode::AudioSynced ? "audio-synced" : "direct",
                    s.midi_bridge.hmac_active ? 1 : 0, s.midi_bridge.hub_online ? 1 : 0,
                    static_cast<unsigned long long>(s.midi_bridge.sub_acks),
                    static_cast<unsigned long long>(s.midi_bridge.tx_events),
                    static_cast<unsigned long long>(s.midi_bridge.tx_packets),
                    static_cast<unsigned long long>(s.midi_bridge.rx_events),
                    static_cast<unsigned long long>(s.midi_bridge.rx_packets),
                    static_cast<unsigned long long>(s.midi_bridge.rx_dedup),
                    static_cast<unsigned long long>(s.midi_bridge.auth_failures),
                    mb_rcvd);
    }
    if (c.cspl2_sync || c.iem_bus > 0u) {
        std::printf("CL_STAGEBOX cspl2_online=%d cspl2_rx=%llu cspl2_rej=%llu names=%u ch1=\"%s\" iem_bus=%u iem_online=%d iem_fsmp=%u iem_pkts=%llu iem_frames=%llu iem_healed=%llu iem_drops=%llu iem_l_db=%.1f iem_r_db=%.1f\n",
                    s.stagebox.cspl2_online ? 1 : 0,
                    static_cast<unsigned long long>(s.stagebox.cspl2_rx_manifests),
                    static_cast<unsigned long long>(s.stagebox.cspl2_auth_rejected),
                    s.stagebox.synced_names_count, e.channel_name(0u).c_str(),
                    s.stagebox.iem_bus, s.stagebox.iem_online ? 1 : 0, s.stagebox.iem_frame_samples,
                    static_cast<unsigned long long>(s.stagebox.iem_rx_packets),
                    static_cast<unsigned long long>(s.stagebox.iem_rx_frames),
                    static_cast<unsigned long long>(s.stagebox.iem_twintail_healed),
                    static_cast<unsigned long long>(s.stagebox.iem_dropouts),
                    s.stagebox.iem_peak_l_dbfs, s.stagebox.iem_peak_r_dbfs);
    }
    std::printf("CL_SUMMARY state=\"%s\" tx_frames=%llu rx_frames=%llu complete=%llu exact=%llu mismatch=%llu max_err=%d healed=%llu plc=%llu underruns=%llu link_gaps=%llu cpu_avg=%.2f%% ram_max=%.1f MB\n",
                state_name(s.state), static_cast<unsigned long long>(s.tx_frames), static_cast<unsigned long long>(s.rx_frames), static_cast<unsigned long long>(s.rx_complete),
                static_cast<unsigned long long>(s.rx_exact), static_cast<unsigned long long>(s.rx_mismatch), s.rx_max_err, static_cast<unsigned long long>(s.rx_healed),
                static_cast<unsigned long long>(s.rx_plc_frames), static_cast<unsigned long long>(s.rx_underruns), static_cast<unsigned long long>(s.rx_link_gaps),
                cpu_n > 0 ? cpu_sum / cpu_n : 0.0, ram_max);
    return 0;
}
