#include "cl_midi_bridge.hpp"

#include "ulac_udp_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <CoreMIDI/CoreMIDI.h>
#endif
#endif

namespace crosslink {

namespace {

uint64_t now_us() noexcept {
    return static_cast<uint64_t>(ulac::net::monotonic_time_ns() / 1000LL);
}

#if defined(_WIN32)
using SockT = SOCKET;
constexpr SockT kBadSock = INVALID_SOCKET;
void ensure_wsa() noexcept {
    static const bool kOk = []() { WSADATA w{}; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    (void)kOk;
}
void close_sock(SockT &s) noexcept { if (s != kBadSock) { closesocket(s); s = kBadSock; } }
void set_nonblock(SockT s) noexcept { u_long nb = 1u; (void)ioctlsocket(s, FIONBIO, &nb); }

void CALLBACK winmm_in_cb(HMIDIIN, UINT msg, DWORD_PTR inst, DWORD_PTR param1, DWORD_PTR) {
    if (msg != MIM_DATA || inst == 0) return;
    const uint8_t st = static_cast<uint8_t>(param1 & 0xFFu);
    if (st < 0x80u || st == 0xF0u || st == 0xF7u || st == 0xFEu) return; /* filter active-sensing / sysex fragments */
    const uint8_t d1 = static_cast<uint8_t>((param1 >> 8) & 0x7Fu);
    const uint8_t d2 = static_cast<uint8_t>((param1 >> 16) & 0x7Fu);
    reinterpret_cast<LanMidiBridge *>(inst)->on_os_midi_in(st, d1, d2, now_us());
}
#else
using SockT = int;
constexpr SockT kBadSock = -1;
void ensure_wsa() noexcept {}
void close_sock(SockT &s) noexcept { if (s >= 0) { ::close(s); s = -1; } }
void set_nonblock(SockT s) noexcept {
    const int fl = ::fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(s, F_SETFL, fl | O_NONBLOCK);
}
#endif

bool parse_host_port(const std::string &spec, uint16_t def_port, uint32_t &ip_be, uint16_t &port_out) noexcept {
    if (spec.empty()) return false;
    std::string h = spec;
    uint16_t p = def_port;
    const size_t c = spec.find(':');
    if (c != std::string::npos) {
        h = spec.substr(0, c);
        const int pv = std::atoi(spec.c_str() + c + 1u);
        if (pv > 0 && pv <= 65535) p = static_cast<uint16_t>(pv);
    }
    in_addr ia{};
    if (::inet_pton(AF_INET, h.c_str(), &ia) != 1) return false;
    ip_be = ia.s_addr;
    port_out = p;
    return true;
}

#if defined(_WIN32)
bool match_port_name(const std::string &dev, const std::string &want) {
    if (want == "off" || want == "none") return false;
    if (want.empty() || want == "auto") {
        return dev.find("CrossLink") != std::string::npos ||
               dev.find("loopMIDI")  != std::string::npos ||
               dev.find("Chrono")    != std::string::npos ||
               dev.find("LanVid")    != std::string::npos;
    }
    return dev.find(want) != std::string::npos;
}
#endif

} /* namespace */

LanMidiBridge::LanMidiBridge() {
    ensure_wsa();
    chrono::tandem::derive_default_tandem_key(key32_);
    if (const char *env_hex = std::getenv("CHRONO_TANDEM_KEY_HEX")) {
        (void)chrono::tandem::parse_key_hex32(env_hex, key32_);
    }
    has_key_.store(true, std::memory_order_relaxed);
    std::snprintf(in_backend_, sizeof(in_backend_), "none");
    std::snprintf(out_backend_, sizeof(out_backend_), "none");
}

LanMidiBridge::~LanMidiBridge() {
    stop();
}

std::vector<std::string> LanMidiBridge::list_inputs() {
    std::vector<std::string> v;
#if defined(_WIN32)
    const UINT n = midiInGetNumDevs();
    for (UINT i = 0; i < n; ++i) {
        MIDIINCAPSA caps{};
        if (midiInGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR && caps.szPname[0] != '\0')
            v.emplace_back(caps.szPname);
    }
#elif defined(__APPLE__)
    const ItemCount n = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < n; ++i) {
        MIDIEndpointRef ep = MIDIGetSource(i);
        CFStringRef nm = nullptr;
        if (ep != 0 && MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &nm) == noErr && nm != nullptr) {
            char b[128]{};
            CFStringGetCString(nm, b, sizeof(b), kCFStringEncodingUTF8);
            CFRelease(nm);
            if (b[0] != '\0') v.emplace_back(b);
        }
    }
#endif
    return v;
}

std::vector<std::string> LanMidiBridge::list_outputs() {
    std::vector<std::string> v;
#if defined(_WIN32)
    const UINT n = midiOutGetNumDevs();
    for (UINT i = 0; i < n; ++i) {
        MIDIOUTCAPSA caps{};
        if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR && caps.szPname[0] != '\0')
            v.emplace_back(caps.szPname);
    }
#elif defined(__APPLE__)
    const ItemCount n = MIDIGetNumberOfDestinations();
    for (ItemCount i = 0; i < n; ++i) {
        MIDIEndpointRef ep = MIDIGetDestination(i);
        CFStringRef nm = nullptr;
        if (ep != 0 && MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &nm) == noErr && nm != nullptr) {
            char b[128]{};
            CFStringGetCString(nm, b, sizeof(b), kCFStringEncodingUTF8);
            CFRelease(nm);
            if (b[0] != '\0') v.emplace_back(b);
        }
    }
#endif
    return v;
}

void LanMidiBridge::on_os_midi_in(uint8_t status, uint8_t d1, uint8_t d2, uint64_t ts_us) noexcept {
    (void)in_ring_.push(RawEv{ ts_us, status, d1, d2, 0u });
}

bool LanMidiBridge::inject_event(uint8_t status, uint8_t data1, uint8_t data2, uint8_t port_idx, uint64_t media_ts_us) noexcept {
    return in_ring_.push(RawEv{ media_ts_us != 0u ? media_ts_us : now_us(), status, data1, data2, static_cast<uint8_t>(port_idx & 0x0Fu) });
}

size_t LanMidiBridge::poll_events(ulac::midi::UlacMidiEvent *out, size_t max_events) noexcept {
    if (out == nullptr || max_events == 0u) return 0u;
    size_t n = 0u;
    while (n < max_events && out_ring_.pop(out[n])) ++n;
    return n;
}

void LanMidiBridge::set_auth_key(const uint8_t *key32, bool require_hmac) noexcept {
    std::lock_guard<std::mutex> g(cfg_m_);
    if (key32 != nullptr) {
        std::memcpy(key32_, key32, ULAC_MIDI_KEY_BYTES);
        has_key_.store(true, std::memory_order_release);
    } else {
        has_key_.store(false, std::memory_order_release);
    }
    req_hmac_.store(require_hmac, std::memory_order_release);
    key_epoch_.fetch_add(1u, std::memory_order_acq_rel);
}

void LanMidiBridge::update_stagebox_ip(const std::string &ip, uint16_t port) {
    std::lock_guard<std::mutex> g(cfg_m_);
    uint32_t be = 0u;
    uint16_t pt = port;
    if (parse_host_port(ip, port, be, pt)) {
        hub_ip_be_ = be;
        hub_port_  = pt;
    }
}

bool LanMidiBridge::open_os_ports() {
    std::snprintf(in_backend_, sizeof(in_backend_), "headless-udp");
    std::snprintf(out_backend_, sizeof(out_backend_), "headless-udp");
#if defined(_WIN32)
    if (cfg_.port_in != "off") {
        const UINT nin = midiInGetNumDevs();
        for (UINT i = 0; i < nin; ++i) {
            MIDIINCAPSA caps{};
            if (midiInGetDevCapsA(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            if (match_port_name(caps.szPname, cfg_.port_in)) {
                HMIDIIN hin = nullptr;
                if (midiInOpen(&hin, i, reinterpret_cast<DWORD_PTR>(&winmm_in_cb),
                               reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION) == MMSYSERR_NOERROR) {
                    (void)midiInStart(hin);
                    h_midi_in_ = hin;
                    std::snprintf(in_backend_, sizeof(in_backend_), "WinMM:%.39s", caps.szPname);
                    break;
                }
            }
        }
    }
    if (cfg_.port_out != "off") {
        const UINT nout = midiOutGetNumDevs();
        for (UINT i = 0; i < nout; ++i) {
            MIDIOUTCAPSA caps{};
            if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            if (match_port_name(caps.szPname, cfg_.port_out)) {
                HMIDIOUT hout = nullptr;
                if (midiOutOpen(&hout, i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
                    h_midi_out_ = hout;
                    std::snprintf(out_backend_, sizeof(out_backend_), "WinMM:%.39s", caps.szPname);
                    break;
                }
            }
        }
    }
#elif defined(__APPLE__)
    CFStringRef cname = CFStringCreateWithCString(kCFAllocatorDefault, "CrossLink LAN MIDI", kCFStringEncodingUTF8);
    MIDIClientRef cli = 0;
    if (cname != nullptr && MIDIClientCreate(cname, nullptr, nullptr, &cli) == noErr) {
        cm_client_ = cli;
        MIDIEndpointRef src = 0;
        if (MIDISourceCreate(cli, cname, &src) == noErr) {
            cm_src_ = src;
            std::snprintf(out_backend_, sizeof(out_backend_), "CoreMIDI:CrossLink LAN MIDI");
        }
    }
    if (cname != nullptr) CFRelease(cname);
#endif
    return true;
}

void LanMidiBridge::close_os_ports() {
#if defined(_WIN32)
    if (h_midi_in_ != nullptr) {
        HMIDIIN hin = static_cast<HMIDIIN>(h_midi_in_);
        h_midi_in_ = nullptr;
        (void)midiInStop(hin);
        (void)midiInReset(hin);
        (void)midiInClose(hin);
    }
    if (h_midi_out_ != nullptr) {
        HMIDIOUT hout = static_cast<HMIDIOUT>(h_midi_out_);
        h_midi_out_ = nullptr;
        (void)midiOutReset(hout);
        (void)midiOutClose(hout);
    }
#elif defined(__APPLE__)
    if (cm_src_ != 0u) { MIDIEndpointDispose(cm_src_); cm_src_ = 0u; }
    if (cm_dst_ != 0u) { MIDIEndpointDispose(cm_dst_); cm_dst_ = 0u; }
    if (cm_client_ != 0u) { MIDIClientDispose(cm_client_); cm_client_ = 0u; }
#endif
}

void LanMidiBridge::send_os_midi_out(uint8_t status, uint8_t d1, uint8_t d2) noexcept {
#if defined(_WIN32)
    if (h_midi_out_ != nullptr) {
        const DWORD msg = static_cast<DWORD>(status) | (static_cast<DWORD>(d1) << 8) | (static_cast<DWORD>(d2) << 16);
        (void)midiOutShortMsg(static_cast<HMIDIOUT>(h_midi_out_), msg);
    }
#elif defined(__APPLE__)
    if (cm_src_ != 0u) {
        const uint8_t bytes[3] = { status, d1, d2 };
        MIDIPacketList pl{};
        MIDIPacket *p = MIDIPacketListInit(&pl);
        p = MIDIPacketListAdd(&pl, sizeof(pl), p, 0, 3, bytes);
        if (p != nullptr) (void)MIDIReceived(cm_src_, &pl);
    }
#else
    (void)status; (void)d1; (void)d2;
#endif
}

bool LanMidiBridge::start(const MidiBridgeConfig &cfg) {
    stop();
    if (!cfg.enabled) return false;
    ensure_wsa();

    SockT s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return false;
    int one = 1;
    int tos = 0xB8; /* DSCP 46 EF */
    int sz  = 2 * 1024 * 1024;
    (void)::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
    (void)::setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<const char *>(&tos), sizeof(tos));
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&sz), sizeof(sz));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sz), sizeof(sz));
    set_nonblock(s);

    sockaddr_in b{};
    b.sin_family      = AF_INET;
    b.sin_addr.s_addr = htonl(INADDR_ANY);
    b.sin_port        = htons(cfg.multicast ? cfg.hub_port : 0u);
    if (::bind(s, reinterpret_cast<const sockaddr *>(&b), sizeof(b)) != 0) {
        /* Fallback to ephemeral port if :50215 is already bound locally */
        b.sin_port = htons(0u);
        if (::bind(s, reinterpret_cast<const sockaddr *>(&b), sizeof(b)) != 0) {
            close_sock(s);
            return false;
        }
    }
    sockaddr_in bound{};
#if defined(_WIN32)
    int blen = sizeof(bound);
#else
    socklen_t blen = sizeof(bound);
#endif
    if (::getsockname(s, reinterpret_cast<sockaddr *>(&bound), &blen) == 0) {
        local_port_.store(ntohs(bound.sin_port), std::memory_order_release);
    }

    if (cfg.multicast && ntohs(bound.sin_port) == cfg.hub_port) {
        ip_mreq mr{};
        mr.imr_multiaddr.s_addr = htonl(ULAC_MIDI_MULTICAST_IPV4_HOST);
        if (!cfg.local_nic_ip.empty()) (void)::inet_pton(AF_INET, cfg.local_nic_ip.c_str(), &mr.imr_interface);
        else mr.imr_interface.s_addr = htonl(INADDR_ANY);
        (void)::setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&mr), sizeof(mr));
    }

    {
        std::lock_guard<std::mutex> g(cfg_m_);
        cfg_       = cfg;
        hub_port_  = cfg.hub_port != 0u ? cfg.hub_port : ULAC_MIDI_DEFAULT_PORT;
        hub_ip_be_ = 0u;
        (void)parse_host_port(cfg.stagebox_ip, hub_port_, hub_ip_be_, hub_port_);
        if (cfg.has_key) {
            std::memcpy(key32_, cfg.key32, ULAC_MIDI_KEY_BYTES);
            has_key_.store(true, std::memory_order_relaxed);
        }
        req_hmac_.store(cfg.require_hmac, std::memory_order_relaxed);
        key_epoch_.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
        sock_ = static_cast<uintptr_t>(s);
#else
        sock_ = s;
#endif
        open_os_ports();
    }

    in_ring_.clear();
    out_ring_.clear();
    tx_ev_.store(0u); tx_pkt_.store(0u); rx_ev_.store(0u); rx_pkt_.store(0u);
    rx_dedup_.store(0u); auth_fail_.store(0u); sub_acks_.store(0u);
    hub_online_.store(false, std::memory_order_relaxed);
    quit_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    th_ = std::thread([this]() { worker_main(); });
    return true;
}

void LanMidiBridge::stop() {
    quit_.store(true, std::memory_order_release);
    if (th_.joinable()) th_.join();
    running_.store(false, std::memory_order_release);
    hub_online_.store(false, std::memory_order_relaxed);
    local_port_.store(0u, std::memory_order_release);

    std::lock_guard<std::mutex> g(cfg_m_);
    close_os_ports();
#if defined(_WIN32)
    SockT s = static_cast<SockT>(sock_);
    close_sock(s);
    sock_ = ~static_cast<uintptr_t>(0);
#else
    close_sock(sock_);
#endif
}

MidiBridgeStats LanMidiBridge::stats() const noexcept {
    MidiBridgeStats s{};
    s.running       = running_.load(std::memory_order_relaxed);
    s.hub_online    = hub_online_.load(std::memory_order_relaxed);
    s.hmac_active   = has_key_.load(std::memory_order_relaxed) && req_hmac_.load(std::memory_order_relaxed);
    s.local_port    = local_port_.load(std::memory_order_relaxed);
    s.tx_events     = tx_ev_.load(std::memory_order_relaxed);
    s.tx_packets    = tx_pkt_.load(std::memory_order_relaxed);
    s.rx_events     = rx_ev_.load(std::memory_order_relaxed);
    s.rx_packets    = rx_pkt_.load(std::memory_order_relaxed);
    s.rx_dedup      = rx_dedup_.load(std::memory_order_relaxed);
    s.auth_failures = auth_fail_.load(std::memory_order_relaxed);
    s.sub_acks      = sub_acks_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(cfg_m_);
    std::memcpy(s.in_backend, in_backend_, sizeof(s.in_backend));
    std::memcpy(s.out_backend, out_backend_, sizeof(s.out_backend));
    return s;
}

void LanMidiBridge::worker_main() {
    const uint32_t client_id = static_cast<uint32_t>((now_us() ^ 0x434C4D32ULL) | 1ULL);
    ulac::midi::UlacMidiTx tx(client_id);
    ulac::midi::UlacMidiRx rx;
    ulac::midi::UlacMidiDejitterQueue<512> dq;

    uint32_t seen_epoch = 0u;
    uint8_t  local_key[ULAC_MIDI_KEY_BYTES]{};
    bool     use_hmac = false;
    MidiBridgeMode mode = MidiBridgeMode::Direct;
    uint32_t sr = 48000u;
    uint32_t delay_us = 1000u;
    std::string node_nm;
    {
        std::lock_guard<std::mutex> g(cfg_m_);
        mode     = cfg_.mode;
        sr       = cfg_.sample_rate;
        delay_us = (mode == MidiBridgeMode::AudioSynced)
                       ? static_cast<uint32_t>(std::clamp(cfg_.buffer_ms, 2.0, 20.0) * 1000.0)
                       : 1000u;
        node_nm  = cfg_.node_name;
    }
    dq.configure(mode == MidiBridgeMode::AudioSynced ? ulac::midi::UlacMidiSyncMode::AudioSynced
                                                     : ulac::midi::UlacMidiSyncMode::DirectLowLatency,
                 sr, delay_us);

    auto sync_keys = [&]() {
        const uint32_t ep = key_epoch_.load(std::memory_order_acquire);
        if (ep == seen_epoch) return;
        seen_epoch = ep;
        const bool req = req_hmac_.load(std::memory_order_acquire);
        const bool hk  = has_key_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> g(cfg_m_);
            std::memcpy(local_key, key32_, ULAC_MIDI_KEY_BYTES);
        }
        use_hmac = hk && req;
        if (use_hmac) {
            tx.set_auth_key(local_key);
            rx.set_auth_key(local_key, true);
        } else if (hk) {
            tx.clear_auth_key();
            rx.set_auth_key(local_key, false);
        } else {
            tx.clear_auth_key();
            rx.clear_auth_key();
        }
    };

    auto send_sub = [&](uint8_t op) {
        uint32_t ip_be = 0u;
        uint16_t port  = ULAC_MIDI_DEFAULT_PORT;
        SockT s = kBadSock;
        {
            std::lock_guard<std::mutex> g(cfg_m_);
            ip_be = hub_ip_be_;
            port  = hub_port_;
#if defined(_WIN32)
            s = static_cast<SockT>(sock_);
#else
            s = sock_;
#endif
        }
        if (s == kBadSock || ip_be == 0u) return;
        ulac::midi::UlacMidiSubPacket sp{};
        sp.op          = op;
        sp.flags       = static_cast<uint8_t>((mode == MidiBridgeMode::AudioSynced ? ulac::midi::kSubFlagAudioSynced
                                                                                   : ulac::midi::kSubFlagDirectLowLat) |
                                              ulac::midi::kSubFlagSendToHub);
        sp.port_mask   = 0xFFFFu;
        sp.ch_mask     = 0xFFFFu;
        sp.listen_port = local_port_.load(std::memory_order_relaxed);
        sp.client_id   = client_id;
        std::snprintf(sp.name, sizeof(sp.name), "%.*s", 14, node_nm.empty() ? "CrossLink" : node_nm.c_str());
        uint8_t sb[ULAC_MIDI_SUB_PKT_BYTES];
        const size_t n = ulac::midi::write_sub_packet(sb, sizeof(sb), sp, use_hmac ? local_key : nullptr);
        sockaddr_in dst{};
        dst.sin_family      = AF_INET;
        dst.sin_addr.s_addr = ip_be;
        dst.sin_port        = htons(port);
        (void)::sendto(s, reinterpret_cast<const char *>(sb), static_cast<int>(n), 0,
                       reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
    };

    sync_keys();
    send_sub(ulac::midi::kSubOpHello);

    uint64_t last_sub_us = now_us();
    uint64_t last_rx_us  = 0u;
    uint64_t next_hb_us  = 0u;
    bool     ever_tx     = false;
    uint8_t  buf[1500];

    while (!quit_.load(std::memory_order_acquire)) {
        sync_keys();
        const uint64_t t_us = now_us();
        if (t_us - last_sub_us >= 1200000ULL) {
            send_sub(ulac::midi::kSubOpHello);
            last_sub_us = t_us;
        }

        SockT s = kBadSock;
        uint32_t dst_ip_be = 0u;
        uint16_t dst_port  = ULAC_MIDI_DEFAULT_PORT;
        {
            std::lock_guard<std::mutex> g(cfg_m_);
#if defined(_WIN32)
            s = static_cast<SockT>(sock_);
#else
            s = sock_;
#endif
            dst_ip_be = hub_ip_be_;
            dst_port  = hub_port_;
        }

        /* 1. Outbound TX: drain lock-free in_ring_ -> UlacMidiTx (16-event redundancy + 25 ms heartbeats) */
        RawEv rev{};
        uint32_t pushed = 0u;
        while (pushed < 16u && in_ring_.pop(rev)) {
            (void)tx.push_event(rev.ts_us, rev.status, rev.d1, rev.d2, rev.port);
            ++pushed;
        }
        if (pushed > 0u) {
            ever_tx = true;
            tx_ev_.fetch_add(pushed, std::memory_order_relaxed);
        }
        if (s != kBadSock && dst_ip_be != 0u &&
            (pushed > 0u || tx.has_pending_retransmit() || (ever_tx && t_us >= next_hb_us))) {
            const bool hb = (pushed == 0u && !tx.has_pending_retransmit());
            const size_t plen = tx.build_datagram(buf, sizeof(buf), t_us, hb, /*use_cl_v1=*/false);
            if (plen > 0u) {
                sockaddr_in dst{};
                dst.sin_family      = AF_INET;
                dst.sin_addr.s_addr = dst_ip_be;
                dst.sin_port        = htons(dst_port);
                if (::sendto(s, reinterpret_cast<const char *>(buf), static_cast<int>(plen), 0,
                             reinterpret_cast<const sockaddr *>(&dst), sizeof(dst)) > 0) {
                    tx_pkt_.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            next_hb_us = t_us + (pushed > 0u || tx.has_pending_retransmit()
                                     ? 2000ULL
                                     : static_cast<uint64_t>(ULAC_MIDI_HEARTBEAT_MS) * 1000ULL);
        }

        /* 2. Inbound RX: drain UDP :50215 -> CMID Ack or UlacMidiRx -> UlacMidiDejitterQueue */
        bool busy = (pushed > 0u);
        if (s != kBadSock) {
            for (int k = 0; k < 32; ++k) {
                sockaddr_in src{};
#if defined(_WIN32)
                int slen = sizeof(src);
#else
                socklen_t slen = sizeof(src);
#endif
                const int nr = ::recvfrom(s, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                          reinterpret_cast<sockaddr *>(&src), &slen);
                if (nr <= 0) break;
                busy = true;

                ulac::midi::UlacMidiSubPacket sp{};
                if (ulac::midi::parse_sub_packet(buf, static_cast<size_t>(nr), sp,
                                                 use_hmac ? local_key : nullptr, false)) {
                    if (sp.op == ulac::midi::kSubOpAck) {
                        sub_acks_.fetch_add(1u, std::memory_order_relaxed);
                        last_rx_us = t_us;
                        hub_online_.store(true, std::memory_order_relaxed);
                    }
                    continue;
                }

                ulac::midi::UlacMidiEvent evs[ULAC_MIDI_MAX_EVENTS_PER_PKT];
                uint16_t n_new = 0u;
                if (rx.ingest_datagram(buf, static_cast<size_t>(nr), evs, ULAC_MIDI_MAX_EVENTS_PER_PKT, n_new)) {
                    rx_pkt_.fetch_add(1u, std::memory_order_relaxed);
                    last_rx_us = t_us;
                    hub_online_.store(true, std::memory_order_relaxed);
                    for (uint16_t i = 0u; i < n_new; ++i) {
                        if (evs[i].media_ts_us == 0u || evs[i].media_ts_us > t_us + 500000ULL ||
                            t_us > evs[i].media_ts_us + 500000ULL) {
                            /* Cross-machine unsynced wallclock fallback: anchor relative to local arrival */
                            evs[i].media_ts_us = t_us;
                        }
                        (void)dq.push(evs[i]);
                    }
                }
                rx_dedup_.store(rx.duplicates(), std::memory_order_relaxed);
                auth_fail_.store(rx.auth_failures(), std::memory_order_relaxed);
            }
        }

        /* 3. Dispatch due events from UlacMidiDejitterQueue -> OS MIDI OUT + Engine out_ring_ */
        ulac::midi::ScheduledMidiEvent due[32];
        const size_t ndue = dq.pop_direct(now_us(), due, 32u);
        for (size_t i = 0u; i < ndue; ++i) {
            send_os_midi_out(due[i].ev.status, due[i].ev.data1, due[i].ev.data2);
            (void)out_ring_.push(due[i].ev);
        }
        if (ndue > 0u) {
            rx_ev_.fetch_add(ndue, std::memory_order_relaxed);
            busy = true;
        }

        if (last_rx_us > 0u && (t_us - last_rx_us) > 4000000ULL) {
            hub_online_.store(false, std::memory_order_relaxed);
        }
        if (!busy) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    /* Flush any remaining queued events so zero Note-Offs are ever lost on stop */
    ulac::midi::ScheduledMidiEvent rem[64];
    while (const size_t n = dq.pop_direct(UINT64_MAX / 2ULL, rem, 64u)) {
        for (size_t i = 0u; i < n; ++i) {
            send_os_midi_out(rem[i].ev.status, rem[i].ev.data1, rem[i].ev.data2);
            (void)out_ring_.push(rem[i].ev);
        }
        rx_ev_.fetch_add(n, std::memory_order_relaxed);
    }
    send_sub(ulac::midi::kSubOpUnsubscribe);
}

} /* namespace crosslink */
