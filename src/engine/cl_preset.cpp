#include "cl_preset.hpp"
#include <lanvid/fs_utf8.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace crosslink {

namespace {

const char *kMagic = "# CrossLink preset v2 (ULAC-256 Edition)";

void put_map(std::ostringstream &o, const char *pfx, const PatchMap &m) {
    for (uint32_t d = 0u; d < kPatchCh; ++d)
        if (m.src[d] != static_cast<int16_t>(d)) o << pfx << ".src." << d << " = " << m.src[d] << "\n";
    for (uint32_t w = 0u; w < kPatchCh / 64u; ++w) {
        if (m.mute[w] != 0u) o << pfx << ".mute." << w << " = " << m.mute[w] << "\n";
        if (m.solo[w] != 0u) o << pfx << ".solo." << w << " = " << m.solo[w] << "\n";
    }
}

std::string trim(const std::string &s) {
    size_t a = 0u, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r')) --b;
    return s.substr(a, b - a);
}

void identity(PatchMap &m) {
    std::memset(&m, 0, sizeof(m));
    for (uint32_t d = 0u; d < kPatchCh; ++d) m.src[d] = static_cast<int16_t>(d);
}

} /* namespace */

std::string preset_to_text(const EngineConfig &c, const PatchMap &tx, const PatchMap &rx) {
    std::ostringstream o;
    o << kMagic << "\n";
    o << "mode = " << static_cast<int>(c.mode) << "\n";
    o << "channels = " << c.channels << "\n";
    o << "sample_rate = " << c.sample_rate << "\n";
    o << "# frame_samples: 32 / 48 / 96 / 192, 0 = 1 ms; prewarm_ms: 0 = by transport (Ethernet / Jumbo 20 ms, Wi-Fi 200 ms)\n";
    o << "frame_samples = " << c.frame_samples << "\n";
    o << "prewarm_ms = " << c.prewarm_ms << "\n";
    o << "# shm_name: virtual-driver bus slot, empty = system slot, e.g. CrossLink_DAW_Direct\n";
    o << "shm_name = " << c.shm_name << "\n";
    o << "bit_depth = " << static_cast<int>(c.bit_depth) << "\n";
    o << "quality = " << static_cast<int>(c.quality) << "\n";
    o << "transport = " << static_cast<int>(c.transport) << "\n";
    o << "fec = " << static_cast<int>(c.fec) << "\n";
    o << "buffer = " << static_cast<int>(c.buffer) << "\n";
    char b[32];
    std::snprintf(b, sizeof(b), "%.3f", c.buffer_ms);
    o << "buffer_ms = " << b << "\n";
    o << "asrc = " << static_cast<int>(c.asrc) << "\n";
    o << "tx_threads = " << static_cast<int>(c.tx_threads) << "\n";
    o << "rx_threads = " << static_cast<int>(c.rx_threads) << "\n";
    o << "av_delay_ms = " << c.av_delay_ms << "\n";
    o << "peer_ip = " << c.peer_ip << "\n";
    o << "peer_port = " << c.peer_port << "\n";
    o << "listen_port = " << c.listen_port << "\n";
    o << "primary_nic = " << c.primary_nic << "\n";
    o << "secondary_nic = " << c.secondary_nic << "\n";
    o << "peer_ip_b = " << c.peer_ip_b << "\n";
    o << "source = " << static_cast<int>(c.source) << "\n";
    o << "sink = " << static_cast<int>(c.sink) << "\n";
    o << "test_signal = " << static_cast<int>(c.test_signal) << "\n";
    o << "physical_device = " << c.physical_device << "\n";
    o << "physical_backend = " << c.physical_backend << "\n";
    o << "physical_channels = " << c.physical_channels << "\n";
    o << "node_name = " << c.node_name << "\n";
    o << "verify = " << (c.verify ? 1 : 0) << "\n";
    o << "cspl2_sync = " << (c.cspl2_sync ? 1 : 0) << "\n";
    o << "cspl2_port = " << c.cspl2_port << "\n";
    o << "midi_bridge = " << (c.midi_bridge ? 1 : 0) << "\n";
    o << "midi_mode = " << static_cast<int>(c.midi_mode) << "\n";
    o << "midi_multicast = " << (c.midi_multicast ? 1 : 0) << "\n";
    o << "midi_require_hmac = " << (c.midi_require_hmac ? 1 : 0) << "\n";
    o << "midi_port = " << c.midi_port << "\n";
    o << "midi_stagebox_ip = " << c.midi_stagebox_ip << "\n";
    o << "midi_port_in = " << c.midi_port_in << "\n";
    o << "midi_port_out = " << c.midi_port_out << "\n";
    o << "iem_bus = " << static_cast<int>(c.iem_bus) << "\n";
    o << "iem_port = " << c.iem_port << "\n";
    o << "simple_on_air = " << (c.simple_on_air ? 1 : 0) << "\n";
    o << "daw_return_ch_l = " << c.daw_return_ch_l << "\n";
    o << "daw_return_ch_r = " << c.daw_return_ch_r << "\n";
    o << "direct_server_preview = " << (c.direct_server_preview ? 1 : 0) << "\n";
    put_map(o, "tx", tx);
    put_map(o, "rx", rx);
    return o.str();
}

bool preset_from_text(const std::string &text, EngineConfig &out, PatchMap &tx_out, PatchMap &rx_out, std::string &err) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || trim(line) != kMagic) { err = "not a CrossLink preset (.clnk v2)"; return false; }
    EngineConfig c = out;
    PatchMap tx{}, rx{};
    identity(tx);
    identity(rx);
    int lineno = 1;
    while (std::getline(in, line)) {
        ++lineno;
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { err = "line " + std::to_string(lineno) + ": no '='"; return false; }
        const std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1u));
        const long long iv = std::strtoll(v.c_str(), nullptr, 10);
        if (k == "mode") c.mode = static_cast<Mode>(iv);
        else if (k == "channels") c.channels = static_cast<uint16_t>(iv);
        else if (k == "sample_rate") c.sample_rate = static_cast<uint32_t>(iv);
        else if (k == "frame_samples") c.frame_samples = static_cast<uint16_t>(iv);
        else if (k == "prewarm_ms") c.prewarm_ms = static_cast<uint32_t>(iv);
        else if (k == "shm_name") c.shm_name = v;
        else if (k == "bit_depth") c.bit_depth = static_cast<uint8_t>(iv);
        else if (k == "quality") c.quality = static_cast<Quality>(iv);
        else if (k == "transport") c.transport = static_cast<Transport>(iv);
        else if (k == "fec") c.fec = static_cast<Fec>(iv);
        else if (k == "buffer") c.buffer = static_cast<BufferMode>(iv);
        else if (k == "buffer_ms") c.buffer_ms = std::strtod(v.c_str(), nullptr);
        else if (k == "asrc") c.asrc = static_cast<AsrcMode>(iv);
        else if (k == "tx_threads") c.tx_threads = static_cast<uint8_t>(iv);
        else if (k == "rx_threads") c.rx_threads = static_cast<uint8_t>(iv);
        else if (k == "av_delay_ms") c.av_delay_ms = static_cast<uint32_t>(iv);
        else if (k == "peer_ip") c.peer_ip = v;
        else if (k == "peer_port") c.peer_port = static_cast<uint16_t>(iv);
        else if (k == "listen_port") c.listen_port = static_cast<uint16_t>(iv);
        else if (k == "primary_nic") c.primary_nic = v;
        else if (k == "secondary_nic") c.secondary_nic = v;
        else if (k == "peer_ip_b") c.peer_ip_b = v;
        else if (k == "source") c.source = static_cast<AudioSource>(iv);
        else if (k == "sink") c.sink = static_cast<AudioSink>(iv);
        else if (k == "test_signal") c.test_signal = static_cast<TestSignal>(iv);
        else if (k == "physical_device") c.physical_device = v;
        else if (k == "physical_backend") c.physical_backend = v;
        else if (k == "physical_channels") c.physical_channels = static_cast<uint16_t>(iv);
        else if (k == "node_name") c.node_name = v;
        else if (k == "verify") c.verify = iv != 0;
        else if (k == "cspl2_sync") c.cspl2_sync = iv != 0;
        else if (k == "cspl2_port") c.cspl2_port = static_cast<uint16_t>(iv);
        else if (k == "midi_bridge") c.midi_bridge = iv != 0;
        else if (k == "midi_mode") c.midi_mode = iv != 0 ? MidiBridgeMode::AudioSynced : MidiBridgeMode::Direct;
        else if (k == "midi_multicast") c.midi_multicast = iv != 0;
        else if (k == "midi_require_hmac") c.midi_require_hmac = iv != 0;
        else if (k == "midi_port") c.midi_port = static_cast<uint16_t>(iv);
        else if (k == "midi_stagebox_ip") c.midi_stagebox_ip = v;
        else if (k == "midi_port_in") c.midi_port_in = v;
        else if (k == "midi_port_out") c.midi_port_out = v;
        else if (k == "iem_bus") c.iem_bus = static_cast<uint8_t>(iv >= 0 && iv <= 16 ? iv : 0);
        else if (k == "iem_port") c.iem_port = static_cast<uint16_t>(iv);
        else if (k == "simple_on_air") c.simple_on_air = iv != 0;
        else if (k == "daw_return_ch_l") c.daw_return_ch_l = static_cast<uint16_t>(iv >= 0 && iv < 256 ? iv : 0);
        else if (k == "daw_return_ch_r") c.daw_return_ch_r = static_cast<uint16_t>(iv >= 0 && iv < 256 ? iv : 1);
        else if (k == "direct_server_preview") c.direct_server_preview = iv != 0;
        else if (k.size() > 3u && (k.compare(0, 3, "tx.") == 0 || k.compare(0, 3, "rx.") == 0)) {
            PatchMap &m = k[0] == 't' ? tx : rx;
            const std::string rest = k.substr(3u);
            const size_t dot = rest.find('.');
            if (dot == std::string::npos) { err = "line " + std::to_string(lineno) + ": bad patch key"; return false; }
            const std::string what = rest.substr(0, dot);
            const unsigned long idx = std::strtoul(rest.c_str() + dot + 1u, nullptr, 10);
            if (what == "src" && idx < kPatchCh) m.src[idx] = static_cast<int16_t>(iv >= -1 && iv < static_cast<long long>(kPatchCh) ? iv : -1);
            else if (what == "mute" && idx < kPatchCh / 64u) m.mute[idx] = std::strtoull(v.c_str(), nullptr, 10);
            else if (what == "solo" && idx < kPatchCh / 64u) m.solo[idx] = std::strtoull(v.c_str(), nullptr, 10);
            else { err = "line " + std::to_string(lineno) + ": bad patch key"; return false; }
        }
        /* unknown keys are ignored (forward compatibility) */
    }
    if (static_cast<uint8_t>(c.mode) > 2u || static_cast<uint8_t>(c.source) > 3u || static_cast<uint8_t>(c.sink) > 2u || static_cast<uint8_t>(c.test_signal) > 3u ||
        static_cast<uint8_t>(c.buffer) > 1u || static_cast<uint8_t>(c.asrc) > 1u) {
        err = "preset has an out-of-range enum";
        return false;
    }
    sanitize(c);
    out = c;
    tx_out = tx;
    rx_out = rx;
    return true;
}

bool preset_save(const std::string &path, const EngineConfig &c, const PatchMap &tx, const PatchMap &rx, std::string &err) {
    auto f = lanvid::fs::open_ofstream_utf8(path, std::ios::binary | std::ios::trunc);
    if (!f) { err = "cannot write " + path; return false; }
    f << preset_to_text(c, tx, rx);
    return static_cast<bool>(f);
}

bool preset_load(const std::string &path, EngineConfig &c, PatchMap &tx, PatchMap &rx, std::string &err) {
    auto f = lanvid::fs::open_ifstream_utf8(path, std::ios::binary);
    if (!f) { err = "cannot read " + path; return false; }
    std::ostringstream s;
    s << f.rdbuf();
    return preset_from_text(s.str(), c, tx, rx, err);
}

std::string preset_dir() {
    return lanvid::fs::user_documents_dir("CrossLink/Scenes");
}

} /* namespace crosslink */
