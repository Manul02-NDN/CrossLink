/*
 * test_u4_cspl2_midi_bridge_iem — Phase U4 certification suite for CrossLink v1.2.0-unified:
 *   1. CSPL2 (:50211) 256-ch HMAC-SHA256-64 Stage Name Sync -> Engine::channel_name(),
 *      CrossLink_Broadcast_Tap (obs-lanvid.dll), and CrossLinkAsioV2.dll (IASIO::getChannelInfo),
 *      plus forged / unsigned packet rejection;
 *   2. Built-in LanMidiBridge (ulac/ulac_midi.h LVSP MIDI2 + CMID subscription + HMAC-SHA256-64)
 *      in both Direct and Audio-Synced dejitter modes (0 lost events, duplicate suppression, forged drop);
 *   3. Personal Stage Monitor CIEM2 (:50212) 24-sample (0.50 ms @ 48 kHz) stereo ULAC-256 stream
 *      with 1+1 Twin-Tail single-packet loss recovery (0 zero-dropouts, bit-exact L0 output).
 */

#include "cl_engine.hpp"
#include "chrono/chrono_tandem.h"
#include "crosslink/cl_shm_map.hpp"
#include "ulac/ulac.h"
#include "ulac/ulac_midi.h"
#include "ulac_udp_engine.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "../driver/windows_asio_bridge/cl_iasio.h"
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace crosslink;

namespace {

int g_fails = 0;
#define CHECK(cond, ...)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::printf("FAIL %s:%d ", __FILE__, __LINE__);                              \
            std::printf(__VA_ARGS__);                                                    \
            std::printf("\n");                                                           \
            ++g_fails;                                                                   \
        }                                                                                \
    } while (0)

#if defined(_WIN32)
using SockT = SOCKET;
constexpr SockT kBadSock = INVALID_SOCKET;
void ensure_wsa() {
    static const bool ok = []() { WSADATA w{}; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    (void)ok;
}
void close_sock(SockT &s) { if (s != kBadSock) { closesocket(s); s = kBadSock; } }
void set_nonblock(SockT s) { u_long nb = 1u; (void)ioctlsocket(s, FIONBIO, &nb); }
#else
using SockT = int;
constexpr SockT kBadSock = -1;
void ensure_wsa() {}
void close_sock(SockT &s) { if (s >= 0) { ::close(s); s = -1; } }
void set_nonblock(SockT s) {
    const int fl = ::fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(s, F_SETFL, fl | O_NONBLOCK);
}
#endif

SockT bind_local_ephemeral(uint16_t &port_out) {
    ensure_wsa();
    SockT s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return kBadSock;
    set_nonblock(s);
    sockaddr_in b{};
    b.sin_family = AF_INET;
    b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    b.sin_port = htons(0u);
    if (::bind(s, reinterpret_cast<const sockaddr *>(&b), sizeof(b)) != 0) {
        close_sock(s);
        return kBadSock;
    }
    sockaddr_in bn{};
#if defined(_WIN32)
    int blen = sizeof(bn);
#else
    socklen_t blen = sizeof(bn);
#endif
    (void)::getsockname(s, reinterpret_cast<sockaddr *>(&bn), &blen);
    port_out = ntohs(bn.sin_port);
    return s;
}

std::string expected_stage_name(uint32_t ch) {
    if (ch == 0u)   return "LeadVox";
    if (ch == 1u)   return "KickIn";
    if (ch == 127u) return "StringsL";
    if (ch == 254u) return "StudioTB_L";
    if (ch == 255u) return "StudioTB_R";
    char b[16];
    std::snprintf(b, sizeof(b), "Stg_%03u", ch + 1u);
    return b;
}

const char *kTestKeyHex = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20";

void test_part1_cspl2_256ch_names_and_asio(const char *asio_dll_path) {
    uint8_t key32[32]{};
    CHECK(chrono::tandem::parse_key_hex32(kTestKeyHex, key32), "parse test key hex");

    uint16_t cspl_srv_port = 0u;
    SockT srv = bind_local_ephemeral(cspl_srv_port);
    CHECK(srv != kBadSock && cspl_srv_port != 0u, "bind mock CSPL2 server");

    EngineConfig c{};
    c.mode = Mode::RX;
    c.channels = 256u;
    c.sample_rate = 48000u;
    c.bit_depth = 24u;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50210u;
    c.listen_port = 50241u;
    c.sink = AudioSink::VirtualDriver;
    c.direct_stagebox = true;
    c.enable_broadcast_tap = true;
    c.enable_daw_direct_slot = false;
    c.enable_legacy_mirror = false;
    c.cspl2_sync = true;
    c.cspl2_port = cspl_srv_port;
    c.midi_require_hmac = true;
    c.tandem_key_hex = kTestKeyHex;

    Engine eng;
    CHECK(eng.start(c), "start CrossLinkEngine with CSPL2 sync: %s", eng.status().message);

    /* Wait for signed CHRONO_CSPL2_CMD_PING_SUB from CrossLink StageboxSyncClient */
    sockaddr_in cli_addr{};
    bool got_sub = false;
    chrono::tandem::AntiReplayWindow64 sub_replay;
    for (int w = 0; w < 120 && !got_sub; ++w) {
        uint8_t buf[512];
        sockaddr_in src{};
#if defined(_WIN32)
        int slen = sizeof(src);
#else
        socklen_t slen = sizeof(src);
#endif
        const int nr = ::recvfrom(srv, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                  reinterpret_cast<sockaddr *>(&src), &slen);
        if (nr == static_cast<int>(sizeof(chrono::tandem::Cspl2ControlPacket))) {
            chrono::tandem::Cspl2ControlPacket ctl{};
            std::memcpy(&ctl, buf, sizeof(ctl));
            uint8_t exp_tag[8]{};
            chrono::tandem::hmac_sha256_64(key32, buf, sizeof(ctl) - CHRONO_HMAC64_BYTES, exp_tag);
            if (ctl.magic[0] == 'C' && ctl.magic[1] == 'S' && ctl.magic[2] == 'P' && ctl.magic[3] == 'L' &&
                ctl.version == CHRONO_CSPL2_VERSION && ctl.pkt_type == CHRONO_CSPL2_TYPE_CONTROL_CMD &&
                (ctl.flags & CHRONO_CSPL2_FLAG_HMAC64) != 0U &&
                chrono::tandem::ct_tag8_eq(exp_tag, ctl.hmac64) &&
                sub_replay.accept(ctl.seq_nonce) &&
                ctl.cmd_op == CHRONO_CSPL2_CMD_PING_SUB) {
                cli_addr = src;
                got_sub = true;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    CHECK(got_sub, "received signed CSPL2 PING_SUB from CrossLink");

    if (got_sub) {
        /* Stream 128 signed 1360-byte CSPL2 manifests covering all 256 channel names (2 names per packet) */
        for (uint32_t chunk = 0u; chunk < 128u; ++chunk) {
            chrono::tandem::Cspl2ManifestPacket mp{};
            mp.seq_nonce = 1000ULL + chunk;
            mp.split_rev_64 = chunk + 1u;
            mp.active_channels = 256u;
            mp.sample_rate = 48000u;
            mp.name_chunk_base = static_cast<uint8_t>(chunk * 2u);
            mp.name_chunk_count = 2u;
            const std::string n0 = expected_stage_name(chunk * 2u);
            const std::string n1 = expected_stage_name(chunk * 2u + 1u);
            std::snprintf(mp.ch_names[0], sizeof(mp.ch_names[0]), "%s", n0.c_str());
            std::snprintf(mp.ch_names[1], sizeof(mp.ch_names[1]), "%s", n1.c_str());
            chrono::tandem::sign_cspl2_manifest(mp, key32);
            (void)::sendto(srv, reinterpret_cast<const char *>(&mp), static_cast<int>(sizeof(mp)), 0,
                           reinterpret_cast<const sockaddr *>(&cli_addr), sizeof(cli_addr));
            if ((chunk & 15u) == 15u) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        /* Inject 3 forged / unsigned CSPL2 manifests carrying poisoned names ("HACKED") */
        for (uint32_t bad = 0u; bad < 3u; ++bad) {
            chrono::tandem::Cspl2ManifestPacket forged{};
            forged.magic[0] = 'C'; forged.magic[1] = 'S'; forged.magic[2] = 'P'; forged.magic[3] = 'L';
            forged.version = CHRONO_CSPL2_VERSION;
            forged.pkt_type = CHRONO_CSPL2_TYPE_MANIFEST;
            forged.flags = (bad == 0u) ? 0u : CHRONO_CSPL2_FLAG_HMAC64;
            forged.seq_nonce = 9000ULL + bad;
            forged.split_rev_64 = 900ULL + bad;
            forged.active_channels = 256u;
            forged.name_chunk_base = 0u;
            forged.name_chunk_count = 2u;
            std::snprintf(forged.ch_names[0], sizeof(forged.ch_names[0]), "HACKED_%u", bad);
            forged.hmac64[0] = static_cast<uint8_t>(0xDEu ^ bad);
            forged.hmac64[1] = 0xADu;
            (void)::sendto(srv, reinterpret_cast<const char *>(&forged), static_cast<int>(sizeof(forged)), 0,
                           reinterpret_cast<const sockaddr *>(&cli_addr), sizeof(cli_addr));
        }
    }

    for (int w = 0; w < 80; ++w) {
        const auto sb = eng.status().stagebox;
        if (sb.synced_names_count == 256u && sb.cspl2_auth_rejected >= 3u) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const StageboxSyncStats sb = eng.status().stagebox;
    std::printf("U4_CSPL2_NAMES online=%d rx_manifests=%llu synced_names=%u auth_rejected=%llu ch1=\"%s\" ch128=\"%s\" ch256=\"%s\"\n",
                sb.cspl2_online ? 1 : 0,
                static_cast<unsigned long long>(sb.cspl2_rx_manifests),
                sb.synced_names_count,
                static_cast<unsigned long long>(sb.cspl2_auth_rejected),
                eng.channel_name(0u).c_str(),
                eng.channel_name(127u).c_str(),
                eng.channel_name(255u).c_str());

    CHECK(sb.cspl2_online && sb.synced_names_count == 256u && sb.cspl2_auth_rejected == 3u,
          "CSPL2 stats mismatch online=%d names=%u rej=%llu",
          sb.cspl2_online ? 1 : 0, sb.synced_names_count, static_cast<unsigned long long>(sb.cspl2_auth_rejected));

    /* Verify all 256 names in Engine::channel_name() AND in CrossLink_Broadcast_Tap (obs-lanvid.dll) */
    TapMapping tap;
    CHECK(tap.open_slot(CL_SHM_BROADCAST_TAP, false), "open CrossLink_Broadcast_Tap");
    uint32_t tap_name_err = 0u, eng_name_err = 0u;
    for (uint32_t ch = 0u; ch < 256u; ++ch) {
        const std::string exp = expected_stage_name(ch);
        if (eng.channel_name(ch) != exp) ++eng_name_err;
        if (tap.block() == nullptr || exp != tap.block()->ch_names[ch]) ++tap_name_err;
    }
    CHECK(eng_name_err == 0u && tap_name_err == 0u, "256-ch name mismatch eng=%u tap=%u", eng_name_err, tap_name_err);

#if defined(_WIN32)
    /* Verify CrossLinkAsioV2.dll IASIO::getChannelInfo sees live 256-ch stage names! */
    if (asio_dll_path != nullptr && asio_dll_path[0] != '\0') {
        (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        HMODULE dll = LoadLibraryA(asio_dll_path);
        CHECK(dll != nullptr, "LoadLibrary(%s)", asio_dll_path);
        if (dll != nullptr) {
            using GetCoFn = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
            auto get_co = reinterpret_cast<GetCoFn>(reinterpret_cast<void *>(GetProcAddress(dll, "DllGetClassObject")));
            const CLSID clsid_v2 = { 0x3cb10ca0, 0x2abf, 0x4844, { 0x96, 0xd9, 0x44, 0xe9, 0x8e, 0xcc, 0x55, 0xd5 } };
            IClassFactory *cf = nullptr;
            if (get_co != nullptr && SUCCEEDED(get_co(clsid_v2, IID_IClassFactory, reinterpret_cast<void **>(&cf))) && cf != nullptr) {
                IASIO *drv = nullptr;
                if (SUCCEEDED(cf->CreateInstance(nullptr, clsid_v2, reinterpret_cast<void **>(&drv))) && drv != nullptr) {
                    CHECK(drv->init(nullptr) == ASIOTrue, "IASIO::init");
                    uint32_t asio_name_err = 0u;
                    for (uint32_t ch : { 0u, 1u, 127u, 254u, 255u }) {
                        ASIOChannelInfo ci{};
                        ci.channel = static_cast<long>(ch);
                        ci.isInput = ASIOTrue;
                        if (drv->getChannelInfo(&ci) != ASE_OK || expected_stage_name(ch) != ci.name) {
                            ++asio_name_err;
                        }
                    }
                    std::printf("U4_ASIO_CHANNEL_NAMES verified_samples=5 err=%u\n", asio_name_err);
                    CHECK(asio_name_err == 0u, "ASIOGetChannelInfo stage name sync errors=%u", asio_name_err);
                    drv->Release();
                }
                cf->Release();
            }
            FreeLibrary(dll);
        }
    }
#else
    (void)asio_dll_path;
#endif

    eng.stop();
    close_sock(srv);
}

void run_midi_bridge_mode_test(MidiBridgeMode mode) {
    uint8_t key32[32]{};
    (void)chrono::tandem::parse_key_hex32(kTestKeyHex, key32);

    uint16_t hub_port = 0u;
    SockT hub = bind_local_ephemeral(hub_port);
    CHECK(hub != kBadSock && hub_port != 0u, "bind mock LAN MIDI2 hub");

    EngineConfig c{};
    c.mode = Mode::TX;
    c.channels = 8u;
    c.sample_rate = 48000u;
    c.bit_depth = 24u;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50245u;
    c.listen_port = 50245u;
    c.source = AudioSource::VirtualDriver;
    c.cspl2_sync = false;
    c.midi_bridge = true;
    c.midi_mode = mode;
    c.midi_require_hmac = true;
    c.midi_port = hub_port;
    c.midi_stagebox_ip = "127.0.0.1";
    c.midi_port_in = "off";
    c.midi_port_out = "off";
    c.buffer_ms = 6.0;
    c.tandem_key_hex = kTestKeyHex;

    Engine eng;
    CHECK(eng.start(c), "start CrossLinkEngine with LanMidiBridge");

    sockaddr_in bridge_addr{};
    bool got_hello = false;
    for (int w = 0; w < 100 && !got_hello; ++w) {
        uint8_t buf[256];
        sockaddr_in src{};
#if defined(_WIN32)
        int slen = sizeof(src);
#else
        socklen_t slen = sizeof(src);
#endif
        const int nr = ::recvfrom(hub, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                  reinterpret_cast<sockaddr *>(&src), &slen);
        if (nr > 0) {
            ulac::midi::UlacMidiSubPacket sp{};
            if (ulac::midi::parse_sub_packet(buf, static_cast<size_t>(nr), sp, key32, true) &&
                sp.op == ulac::midi::kSubOpHello) {
                bridge_addr = src;
                got_hello = true;
                sp.op = ulac::midi::kSubOpAck;
                uint8_t ack[ULAC_MIDI_SUB_PKT_BYTES];
                const size_t alen = ulac::midi::write_sub_packet(ack, sizeof(ack), sp, key32);
                (void)::sendto(hub, reinterpret_cast<const char *>(ack), static_cast<int>(alen), 0,
                               reinterpret_cast<const sockaddr *>(&bridge_addr), sizeof(bridge_addr));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    CHECK(got_hello, "received signed CMID Hello from LanMidiBridge (mode=%u)", static_cast<unsigned>(mode));

    /* 1. Outbound CrossLink -> Xeon Hub: send 40 MIDI events */
    constexpr uint32_t kCount = 40u;
    for (uint32_t i = 0u; i < kCount; ++i) {
        CHECK(eng.send_midi(0x90u, static_cast<uint8_t>(36u + i), static_cast<uint8_t>(64u + i), static_cast<uint8_t>(i & 3u)),
              "eng.send_midi(%u)", i);
    }

    ulac::midi::UlacMidiRx hub_rx;
    hub_rx.set_auth_key(key32, true);
    uint32_t hub_got = 0u, hub_order_err = 0u;
    for (int w = 0; w < 120 && hub_got < kCount; ++w) {
        uint8_t buf[1500];
        sockaddr_in src{};
#if defined(_WIN32)
        int slen = sizeof(src);
#else
        socklen_t slen = sizeof(src);
#endif
        while (true) {
            const int nr = ::recvfrom(hub, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                      reinterpret_cast<sockaddr *>(&src), &slen);
            if (nr <= 0) break;
            ulac::midi::UlacMidiEvent evs[ULAC_MIDI_MAX_EVENTS_PER_PKT];
            uint16_t n_new = 0u;
            if (hub_rx.ingest_datagram(buf, static_cast<size_t>(nr), evs, ULAC_MIDI_MAX_EVENTS_PER_PKT, n_new)) {
                for (uint16_t k = 0u; k < n_new; ++k) {
                    if (evs[k].status != 0x90u || evs[k].data1 != static_cast<uint8_t>(36u + hub_got) ||
                        evs[k].data2 != static_cast<uint8_t>(64u + hub_got)) {
                        ++hub_order_err;
                    }
                    ++hub_got;
                }
            }
        }
        if (hub_got < kCount) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    /* 2. Inbound Xeon Hub -> CrossLink: send 40 signed events + duplicate datagrams + 2 forged datagrams */
    ulac::midi::UlacMidiTx hub_tx(0x58454F4Eu);
    hub_tx.set_auth_key(key32);
    const uint64_t base_us = static_cast<uint64_t>(ulac::net::monotonic_time_ns() / 1000LL);
    for (uint32_t i = 0u; i < kCount; ++i) {
        (void)hub_tx.push_event(base_us + i * 250ULL, 0xB0u, static_cast<uint8_t>(10u + i), static_cast<uint8_t>(20u + i), 1u);
        if ((i % 4u) == 3u) {
            uint8_t pkt[1500];
            const size_t plen = hub_tx.build_datagram(pkt, sizeof(pkt), base_us + i * 250ULL, false, false);
            /* Send twice to verify 1024-event sliding-window deduplicator */
            (void)::sendto(hub, reinterpret_cast<const char *>(pkt), static_cast<int>(plen), 0,
                           reinterpret_cast<const sockaddr *>(&bridge_addr), sizeof(bridge_addr));
            (void)::sendto(hub, reinterpret_cast<const char *>(pkt), static_cast<int>(plen), 0,
                           reinterpret_cast<const sockaddr *>(&bridge_addr), sizeof(bridge_addr));
        }
    }
    /* Inject 2 forged unsigned / tampered LVSP MIDI2 packets */
    for (uint32_t f = 0u; f < 2u; ++f) {
        ulac::midi::UlacMidiTx bad_tx(0xBAD00000u + f);
        (void)bad_tx.push_event(base_us, 0x90u, 99u, 127u, 0u);
        uint8_t bpkt[256];
        const size_t blen = bad_tx.build_datagram(bpkt, sizeof(bpkt), base_us, false, false);
        (void)::sendto(hub, reinterpret_cast<const char *>(bpkt), static_cast<int>(blen), 0,
                       reinterpret_cast<const sockaddr *>(&bridge_addr), sizeof(bridge_addr));
    }

    uint32_t cl_got = 0u, cl_order_err = 0u;
    for (int w = 0; w < 120 && cl_got < kCount; ++w) {
        ulac::midi::UlacMidiEvent evs[32];
        const size_t n = eng.poll_midi(evs, 32u);
        for (size_t k = 0u; k < n; ++k) {
            if (evs[k].status != 0xB0u || evs[k].data1 != static_cast<uint8_t>(10u + cl_got) ||
                evs[k].data2 != static_cast<uint8_t>(20u + cl_got)) {
                ++cl_order_err;
            }
            ++cl_got;
        }
        if (cl_got < kCount) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const MidiBridgeStats ms = eng.status().midi_bridge;
    std::printf("U4_MIDI_BRIDGE mode=%s hub_online=%d tx=%u/%u rx=%u/%u order_err=%u dedup=%llu auth_fail=%llu acks=%llu\n",
                mode == MidiBridgeMode::AudioSynced ? "AudioSynced" : "Direct",
                ms.hub_online ? 1 : 0, hub_got, kCount, cl_got, kCount,
                hub_order_err + cl_order_err,
                static_cast<unsigned long long>(ms.rx_dedup),
                static_cast<unsigned long long>(ms.auth_failures),
                static_cast<unsigned long long>(ms.sub_acks));

    CHECK(ms.hub_online && hub_got == kCount && cl_got == kCount && hub_order_err == 0u && cl_order_err == 0u,
          "LanMidiBridge event mismatch tx=%u rx=%u err=%u", hub_got, cl_got, hub_order_err + cl_order_err);
    CHECK(ms.rx_dedup > 0u && ms.auth_failures == 2u && ms.sub_acks >= 1u,
          "LanMidiBridge security/dedup mismatch dedup=%llu auth_fail=%llu acks=%llu",
          static_cast<unsigned long long>(ms.rx_dedup),
          static_cast<unsigned long long>(ms.auth_failures),
          static_cast<unsigned long long>(ms.sub_acks));

    eng.stop();
    close_sock(hub);
}

int32_t iem_ref_sample(uint64_t sample_idx, uint32_t ch) {
    const int32_t base = static_cast<int32_t>(((sample_idx * 4099ULL + (ch == 0u ? 101ULL : 7919ULL)) & 0x3FFFFFULL)) - 0x200000;
    return base == 0 ? 12345 : base; /* non-zero everywhere so zero-dropouts are unmistakably caught */
}

void test_part3_ciem2_05ms_twintail() {
    uint8_t key32[32]{};
    (void)chrono::tandem::parse_key_hex32(kTestKeyHex, key32);

    uint16_t iem_srv_port = 0u;
    SockT srv = bind_local_ephemeral(iem_srv_port);
    CHECK(srv != kBadSock && iem_srv_port != 0u, "bind mock CIEM2 server");

    EngineConfig c{};
    c.mode = Mode::TX; /* lightweight personal stage monitor client + talkback TX ready */
    c.channels = 2u;
    c.sample_rate = 48000u;
    c.bit_depth = 24u;
    c.quality = Quality::L0;
    c.peer_ip = "127.0.0.1";
    c.peer_port = 50249u;
    c.listen_port = 50249u;
    c.source = AudioSource::VirtualDriver;
    c.sink = AudioSink::VirtualDriver;
    c.enable_broadcast_tap = true;
    c.cspl2_sync = false;
    c.iem_bus = 3u; /* Aux/IEM Bus 3 */
    c.iem_port = iem_srv_port;
    c.midi_require_hmac = true;
    c.tandem_key_hex = kTestKeyHex;

    Engine eng;
    CHECK(eng.start(c), "start CrossLinkEngine with CIEM2 Bus 3");

    TapMapping tap;
    CHECK(tap.open_slot(CL_SHM_BROADCAST_TAP, false), "open CrossLink_Broadcast_Tap for CIEM2");
    TapReaderCursor cur{};
    /* Advance tap cursor before streaming */
    int32_t drain[512]{};
    (void)tap_read_planar_int32(*tap.block(), cur, 0u, 2u, drain, 256u, 256u, ulac::net::monotonic_time_ns());

    sockaddr_in cli_addr{};
    bool got_iem_sub = false;
    chrono::tandem::AntiReplayWindow64 replay;
    for (int w = 0; w < 120 && !got_iem_sub; ++w) {
        uint8_t buf[256];
        sockaddr_in src{};
#if defined(_WIN32)
        int slen = sizeof(src);
#else
        socklen_t slen = sizeof(src);
#endif
        const int nr = ::recvfrom(srv, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                  reinterpret_cast<sockaddr *>(&src), &slen);
        if (nr == static_cast<int>(sizeof(chrono::tandem::Ciem2SubPacket))) {
            chrono::tandem::Ciem2SubPacket sub{};
            std::memcpy(&sub, buf, sizeof(sub));
            uint8_t exp_tag[8]{};
            chrono::tandem::hmac_sha256_64(key32, buf, sizeof(sub) - CHRONO_HMAC64_BYTES, exp_tag);
            if (sub.magic[0] == 'C' && sub.magic[1] == 'I' && sub.magic[2] == 'E' && sub.magic[3] == 'M' &&
                sub.version == 2U && (sub.flags & 0x01U) != 0U &&
                chrono::tandem::ct_tag8_eq(exp_tag, sub.hmac64) &&
                replay.accept(sub.seq_nonce) &&
                sub.op == 1u && sub.aux_bus == 3u && sub.frame_samples == 24u) {
                cli_addr = src;
                got_iem_sub = true;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    CHECK(got_iem_sub, "received signed CIEM2 Aux 3 (24-sample 0.50 ms) subscription");

    /* Stream 200 x 24-sample (0.50 ms) stereo ULAC-256 L0 packets, dropping every 17th packet on the wire! */
    constexpr uint32_t kTotalFrames = 200u;
    constexpr uint32_t kFsmp = 24u;
    uint32_t dropped_on_wire = 0u;
    std::vector<uint8_t> prev_enc;

    ulac_config_t icfg{};
    icfg.num_channels = 2u;
    icfg.frame_size = kFsmp;
    icfg.bit_depth = 24u;
    icfg.tile_size = 2u;
    icfg.qmode = ULAC_QMODE_PROFILE;
    icfg.profile = 0u;
    icfg.noise_shaping = ULAC_NS_LPC_WEIGHTED;
    icfg.num_threads = 1u;

    std::vector<int32_t> rx_l, rx_r;
    rx_l.reserve(kTotalFrames * kFsmp);
    rx_r.reserve(kTotalFrames * kFsmp);
    int32_t pull_buf[2 * 256]{};

    for (uint32_t seq = 0u; seq < kTotalFrames; ++seq) {
        int32_t pcm[2 * kFsmp]{};
        for (uint32_t i = 0u; i < kFsmp; ++i) {
            pcm[i]         = iem_ref_sample(static_cast<uint64_t>(seq) * kFsmp + i, 0u);
            pcm[kFsmp + i] = iem_ref_sample(static_cast<uint64_t>(seq) * kFsmp + i, 1u);
        }
        uint8_t cur_enc[512];
        size_t cur_len = 0u;
        CHECK(ulac_encode_superframe(&icfg, pcm, cur_enc, sizeof(cur_enc), &cur_len, nullptr) == ULAC_OK && cur_len > 0u,
              "ulac_encode_superframe 24-sample IEM");

        const bool drop_this = (seq > 0u && seq + 1u < kTotalFrames && (seq % 17u) == 0u);
        if (drop_this) {
            ++dropped_on_wire;
        } else {
            chrono::tandem::IemPacketHeader ih{};
            ih.magic[0] = CHRONO_IEM_MAGIC_0; ih.magic[1] = CHRONO_IEM_MAGIC_1;
            ih.magic[2] = CHRONO_IEM_MAGIC_2; ih.magic[3] = CHRONO_IEM_MAGIC_3;
            ih.aux_bus = 3u;
            ih.frame_samples = static_cast<uint8_t>(kFsmp);
            ih.profile = 0u;
            ih.flags = prev_enc.empty() ? 0u : CHRONO_IEM_FLAG_TWIN_TAIL;
            ih.seq = seq;
            ih.cur_len = static_cast<uint16_t>(cur_len);
            ih.prev_len = static_cast<uint16_t>(prev_enc.size());

            uint8_t wire[1200];
            std::memcpy(wire, &ih, sizeof(ih));
            std::memcpy(wire + sizeof(ih), cur_enc, cur_len);
            if (!prev_enc.empty()) std::memcpy(wire + sizeof(ih) + cur_len, prev_enc.data(), prev_enc.size());
            const size_t wlen = sizeof(ih) + cur_len + prev_enc.size();
            (void)::sendto(srv, reinterpret_cast<const char *>(wire), static_cast<int>(wlen), 0,
                           reinterpret_cast<const sockaddr *>(&cli_addr), sizeof(cli_addr));
        }
        prev_enc.assign(cur_enc, cur_enc + cur_len);

        if ((seq & 3u) == 3u) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const uint32_t got = tap_read_planar_int32(*tap.block(), cur, 0u, 2u, pull_buf, 256u, 256u, ulac::net::monotonic_time_ns());
            for (uint32_t i = 0u; i < got; ++i) {
                rx_l.push_back(pull_buf[i]);
                rx_r.push_back(pull_buf[256u + i]);
            }
        }
    }

    for (int w = 0; w < 60 && eng.status().stagebox.iem_rx_frames < kTotalFrames; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const uint32_t got = tap_read_planar_int32(*tap.block(), cur, 0u, 2u, pull_buf, 256u, 256u, ulac::net::monotonic_time_ns());
        for (uint32_t i = 0u; i < got; ++i) {
            rx_l.push_back(pull_buf[i]);
            rx_r.push_back(pull_buf[256u + i]);
        }
    }
    while (true) {
        const uint32_t got = tap_read_planar_int32(*tap.block(), cur, 0u, 2u, pull_buf, 256u, 256u, ulac::net::monotonic_time_ns());
        if (got == 0u) break;
        for (uint32_t i = 0u; i < got; ++i) {
            rx_l.push_back(pull_buf[i]);
            rx_r.push_back(pull_buf[256u + i]);
        }
    }

    int32_t max_err = 0;
    uint32_t zero_dropouts = 0u;
    const size_t want_samples = static_cast<size_t>(kTotalFrames) * kFsmp;
    for (size_t i = 0u; i < std::min(want_samples, rx_l.size()); ++i) {
        if (rx_l[i] == 0 || rx_r[i] == 0) ++zero_dropouts;
        const int32_t dl = std::abs(rx_l[i] - iem_ref_sample(i, 0u));
        const int32_t dr = std::abs(rx_r[i] - iem_ref_sample(i, 1u));
        max_err = std::max(max_err, std::max(dl, dr));
    }

    const StageboxSyncStats sb = eng.status().stagebox;
    std::printf("U4_CIEM2_05MS online=%d bus=%u frame_samples=%u wire_dropped=%u twintail_healed=%llu dropouts=%llu "
                "decoded_frames=%llu tap_samples=%zu/%zu max_err=%d zero_dropouts=%u\n",
                sb.iem_online ? 1 : 0, sb.iem_bus, sb.iem_frame_samples, dropped_on_wire,
                static_cast<unsigned long long>(sb.iem_twintail_healed),
                static_cast<unsigned long long>(sb.iem_dropouts),
                static_cast<unsigned long long>(sb.iem_rx_frames),
                rx_l.size(), want_samples, max_err, zero_dropouts);

    CHECK(sb.iem_online && sb.iem_frame_samples == 24u && sb.iem_twintail_healed == dropped_on_wire &&
          sb.iem_dropouts == 0u && sb.iem_rx_frames == kTotalFrames,
          "CIEM2 stats mismatch healed=%llu/%u drops=%llu frames=%llu",
          static_cast<unsigned long long>(sb.iem_twintail_healed), dropped_on_wire,
          static_cast<unsigned long long>(sb.iem_dropouts),
          static_cast<unsigned long long>(sb.iem_rx_frames));
    CHECK(rx_l.size() == want_samples && max_err == 0 && zero_dropouts == 0u,
          "CIEM2 audio mismatch samples=%zu/%zu max_err=%d zero_dropouts=%u",
          rx_l.size(), want_samples, max_err, zero_dropouts);

    eng.stop();
    close_sock(srv);
}

} /* namespace */

int main(int argc, char **argv) {
    const char *asio_dll = (argc >= 2) ? argv[1] : nullptr;
    test_part1_cspl2_256ch_names_and_asio(asio_dll);
    run_midi_bridge_mode_test(MidiBridgeMode::Direct);
    run_midi_bridge_mode_test(MidiBridgeMode::AudioSynced);
    test_part3_ciem2_05ms_twintail();
    std::printf("%s test_u4_cspl2_midi_bridge_iem failures=%d\n", g_fails == 0 ? "PASS" : "FAIL", g_fails);
    return g_fails == 0 ? 0 : 1;
}
