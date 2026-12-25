#include "cl_stagebox_sync.hpp"

#include "ulac/ulac.h"
#include "ulac_rt_thread.hpp"
#include "ulac_udp_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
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
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace crosslink {

namespace {

#if defined(_WIN32)
using SockT = SOCKET;
constexpr SockT kBadSock = INVALID_SOCKET;
void ensure_wsa() noexcept {
    static const bool kOk = []() { WSADATA w{}; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    (void)kOk;
}
void close_sock(SockT &s) noexcept { if (s != kBadSock) { closesocket(s); s = kBadSock; } }
void set_nonblock(SockT s) noexcept { u_long nb = 1u; (void)ioctlsocket(s, FIONBIO, &nb); }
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

bool parse_ipv4_only(const std::string &spec, uint32_t &ip_be) noexcept {
    if (spec.empty()) return false;
    std::string h = spec;
    const size_t c = spec.find(':');
    if (c != std::string::npos) h.resize(c);
    in_addr ia{};
    if (::inet_pton(AF_INET, h.c_str(), &ia) != 1) return false;
    ip_be = ia.s_addr;
    return true;
}

SockT open_ephemeral_udp(uint16_t &bound_port_out) noexcept {
    SockT s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return kBadSock;
    int one = 1;
    int tos = 0xB8;
    int sz  = 2 * 1024 * 1024;
    (void)::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
    (void)::setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<const char *>(&tos), sizeof(tos));
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&sz), sizeof(sz));
    set_nonblock(s);
    sockaddr_in b{};
    b.sin_family      = AF_INET;
    b.sin_addr.s_addr = htonl(INADDR_ANY);
    b.sin_port        = htons(0u);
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
    if (::getsockname(s, reinterpret_cast<sockaddr *>(&bn), &blen) == 0) {
        bound_port_out = ntohs(bn.sin_port);
    }
    return s;
}

float peak_i24_to_dbfs(const int32_t *pcm, uint32_t n) noexcept {
    int32_t pk = 0;
    for (uint32_t i = 0u; i < n; ++i) {
        const int32_t a = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (a > pk) pk = a;
    }
    if (pk <= 0) return -120.0f;
    return 20.0f * std::log10(static_cast<float>(pk) / 8388608.0f);
}

} /* namespace */

StageboxSyncClient::StageboxSyncClient() {
    ensure_wsa();
    chrono::tandem::derive_default_tandem_key(key32_);
    if (const char *env_hex = std::getenv("CHRONO_TANDEM_KEY_HEX")) {
        (void)chrono::tandem::parse_key_hex32(env_hex, key32_);
    }
    nonce_gen_.store(static_cast<uint64_t>(ulac::net::monotonic_time_ns() / 1000LL) | 1ull, std::memory_order_relaxed);
}

StageboxSyncClient::~StageboxSyncClient() {
    stop();
}

void StageboxSyncClient::update_stagebox_ip(const std::string &ip) {
    std::lock_guard<std::mutex> g(cfg_m_);
    uint32_t be = 0u;
    if (parse_ipv4_only(ip, be)) stage_ip_be_ = be;
}

void StageboxSyncClient::set_auth_key(const uint8_t *key32, bool require_hmac) noexcept {
    std::lock_guard<std::mutex> g(cfg_m_);
    if (key32 != nullptr) std::memcpy(key32_, key32, CHRONO_TANDEM_KEY_BYTES);
    req_hmac_.store(require_hmac, std::memory_order_release);
}

bool StageboxSyncClient::get_channel_name(uint32_t ch, char out16[16]) const noexcept {
    if (ch >= CL_TAP_MAX_CH || out16 == nullptr) return false;
    for (int tries = 0; tries < 8; ++tries) {
        const uint32_t s0 = names_seq_.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) continue;
        const bool has = ((names_mask_[ch >> 6u] >> (ch & 63u)) & 1ull) != 0ull;
        if (has) std::memcpy(out16, names_[ch], 16u);
        else     out16[0] = '\0';
        const uint32_t s1 = names_seq_.load(std::memory_order_acquire);
        if (s0 == s1) return has && out16[0] != '\0';
    }
    out16[0] = '\0';
    return false;
}

StageboxSyncStats StageboxSyncClient::stats() const noexcept {
    StageboxSyncStats s{};
    s.cspl2_online        = cspl2_online_.load(std::memory_order_relaxed);
    s.cspl2_rx_manifests  = cspl2_rx_.load(std::memory_order_relaxed);
    s.cspl2_auth_rejected = cspl2_rej_.load(std::memory_order_relaxed);
    s.synced_names_count  = names_cnt_.load(std::memory_order_relaxed);
    s.cspl2_local_port    = cspl2_local_port_.load(std::memory_order_relaxed);
    s.iem_online          = iem_online_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(cfg_m_);
        s.iem_bus = cfg_.iem_bus;
    }
    s.iem_frame_samples   = iem_rx_fsmp_.load(std::memory_order_relaxed);
    s.iem_local_port      = iem_local_port_.load(std::memory_order_relaxed);
    s.iem_rx_packets      = iem_pkts_.load(std::memory_order_relaxed);
    s.iem_rx_frames       = iem_frames_.load(std::memory_order_relaxed);
    s.iem_twintail_healed = iem_healed_.load(std::memory_order_relaxed);
    s.iem_dropouts        = iem_drops_.load(std::memory_order_relaxed);
    s.iem_peak_l_dbfs     = iem_pk_l_.load(std::memory_order_relaxed);
    s.iem_peak_r_dbfs     = iem_pk_r_.load(std::memory_order_relaxed);
    return s;
}

bool StageboxSyncClient::start(const StageboxSyncConfig &cfg) {
    stop();
    if (!cfg.cspl2_enabled && (cfg.iem_bus == 0u || cfg.iem_bus > 16u)) return false;
    ensure_wsa();

    uint16_t cp = 0u, ip = 0u;
    SockT sc = cfg.cspl2_enabled ? open_ephemeral_udp(cp) : kBadSock;
    SockT si = (cfg.iem_bus >= 1u && cfg.iem_bus <= 16u) ? open_ephemeral_udp(ip) : kBadSock;
    if (sc == kBadSock && si == kBadSock) return false;

    cspl2_local_port_.store(cp, std::memory_order_release);
    iem_local_port_.store(ip, std::memory_order_release);

    {
        std::lock_guard<std::mutex> g(cfg_m_);
        cfg_         = cfg;
        stage_ip_be_ = 0u;
        (void)parse_ipv4_only(cfg.stagebox_ip, stage_ip_be_);
        if (cfg.has_key) std::memcpy(key32_, cfg.key32, CHRONO_TANDEM_KEY_BYTES);
        req_hmac_.store(cfg.require_hmac, std::memory_order_relaxed);
#if defined(_WIN32)
        sock_cspl_ = static_cast<uintptr_t>(sc);
        sock_iem_  = static_cast<uintptr_t>(si);
#else
        sock_cspl_ = sc;
        sock_iem_  = si;
#endif
        const uint32_t s0 = names_seq_.load(std::memory_order_relaxed);
        names_seq_.store(s0 + 1u, std::memory_order_release);
        std::memset(names_, 0, sizeof(names_));
        std::memset(names_mask_, 0, sizeof(names_mask_));
        names_seq_.store(s0 + 2u, std::memory_order_release);
    }

    cspl2_online_.store(false); iem_online_.store(false);
    cspl2_rx_.store(0u); cspl2_rej_.store(0u); names_cnt_.store(0u);
    iem_rx_fsmp_.store(0u); iem_pkts_.store(0u); iem_frames_.store(0u);
    iem_healed_.store(0u); iem_drops_.store(0u);
    iem_pk_l_.store(-120.0f); iem_pk_r_.store(-120.0f);
    quit_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    th_ = std::thread([this]() { worker_main(); });
    return true;
}

void StageboxSyncClient::stop() {
    quit_.store(true, std::memory_order_release);
    if (th_.joinable()) th_.join();
    running_.store(false, std::memory_order_release);
    cspl2_online_.store(false);
    iem_online_.store(false);
    cspl2_local_port_.store(0u);
    iem_local_port_.store(0u);

    std::lock_guard<std::mutex> g(cfg_m_);
#if defined(_WIN32)
    SockT sc = static_cast<SockT>(sock_cspl_);
    SockT si = static_cast<SockT>(sock_iem_);
    close_sock(sc);
    close_sock(si);
    sock_cspl_ = ~static_cast<uintptr_t>(0);
    sock_iem_  = ~static_cast<uintptr_t>(0);
#else
    close_sock(sock_cspl_);
    close_sock(sock_iem_);
#endif
}

void StageboxSyncClient::worker_main() {
    StageboxSyncConfig lc;
    {
        std::lock_guard<std::mutex> g(cfg_m_);
        lc = cfg_;
    }
    if (lc.iem_bus >= 1u && lc.iem_bus <= 16u) {
        /* Promote sub-ms 0.50 ms IEM receiver thread */
        ulac::hal::promote_current_thread_rt(true);
    }

    chrono::tandem::AntiReplayWindow64 replay;
    int64_t  last_cspl_sub_ns = 0;
    int64_t  last_iem_sub_ns  = 0;
    int64_t  last_cspl_rx_ns  = 0;
    int64_t  last_iem_rx_ns   = 0;
    bool     iem_seq_init     = false;
    uint32_t iem_exp_seq      = 0u;
    uint8_t  buf[2048];
    /* Pre-allocated planar decode buffer [2 x 192] (0 heap allocations!) */
    int32_t  iem_pcm[2 * 192]{};
    int32_t  iem_zero[192]{};

    auto send_iem_sub = [&](uint8_t op) {
        uint32_t ip_be = 0u;
        uint8_t  k32[CHRONO_TANDEM_KEY_BYTES]{};
        SockT si = kBadSock;
        {
            std::lock_guard<std::mutex> g(cfg_m_);
            ip_be = stage_ip_be_;
            std::memcpy(k32, key32_, sizeof(k32));
#if defined(_WIN32)
            si = static_cast<SockT>(sock_iem_);
#else
            si = sock_iem_;
#endif
        }
        if (si == kBadSock || ip_be == 0u || lc.iem_bus == 0u) return;
        chrono::tandem::Ciem2SubPacket sub{};
        sub.op            = op;
        sub.aux_bus       = lc.iem_bus;
        sub.frame_samples = (lc.iem_frame_samples == 48u) ? 48u : 24u;
        sub.profile       = std::min<uint8_t>(lc.iem_profile, 2u);
        sub.seq_nonce     = nonce_gen_.fetch_add(1u, std::memory_order_relaxed);
        chrono::tandem::sign_ciem2_sub(sub, k32);
        sockaddr_in dst{};
        dst.sin_family      = AF_INET;
        dst.sin_addr.s_addr = ip_be;
        dst.sin_port        = htons(lc.iem_port);
        (void)::sendto(si, reinterpret_cast<const char *>(&sub), static_cast<int>(sizeof(sub)), 0,
                       reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
    };

    auto send_cspl_sub = [&]() {
        uint32_t ip_be = 0u;
        uint8_t  k32[CHRONO_TANDEM_KEY_BYTES]{};
        SockT sc = kBadSock;
        {
            std::lock_guard<std::mutex> g(cfg_m_);
            ip_be = stage_ip_be_;
            std::memcpy(k32, key32_, sizeof(k32));
#if defined(_WIN32)
            sc = static_cast<SockT>(sock_cspl_);
#else
            sc = sock_cspl_;
#endif
        }
        if (sc == kBadSock || ip_be == 0u) return;
        chrono::tandem::Cspl2ControlPacket ctl{};
        ctl.cmd_op    = CHRONO_CSPL2_CMD_PING_SUB;
        ctl.seq_nonce = nonce_gen_.fetch_add(1u, std::memory_order_relaxed);
        chrono::tandem::sign_cspl2_control(ctl, k32);
        sockaddr_in dst{};
        dst.sin_family      = AF_INET;
        dst.sin_addr.s_addr = ip_be;
        dst.sin_port        = htons(lc.cspl2_port);
        (void)::sendto(sc, reinterpret_cast<const char *>(&ctl), static_cast<int>(sizeof(ctl)), 0,
                       reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
    };

    while (!quit_.load(std::memory_order_acquire)) {
        const int64_t now = ulac::net::monotonic_time_ns();
        bool any_rx = false;

        if (lc.cspl2_enabled && (now - last_cspl_sub_ns) >= 450000000LL) {
            last_cspl_sub_ns = now;
            send_cspl_sub();
        }
        if (lc.iem_bus >= 1u && lc.iem_bus <= 16u && (now - last_iem_sub_ns) >= 800000000LL) {
            last_iem_sub_ns = now;
            send_iem_sub(1u);
        }

        SockT sc = kBadSock, si = kBadSock;
        uint8_t k32[CHRONO_TANDEM_KEY_BYTES]{};
        {
            std::lock_guard<std::mutex> g(cfg_m_);
            std::memcpy(k32, key32_, sizeof(k32));
#if defined(_WIN32)
            sc = static_cast<SockT>(sock_cspl_);
            si = static_cast<SockT>(sock_iem_);
#else
            sc = sock_cspl_;
            si = sock_iem_;
#endif
        }
        const bool req_hmac = req_hmac_.load(std::memory_order_acquire);

        /* 1. Drain 0.50 ms CIEM2 (:50212) stereo personal monitor frames + 1+1 Twin-Tail recovery */
        if (si != kBadSock) {
            for (int iter = 0; iter < 64; ++iter) {
                sockaddr_in src{};
#if defined(_WIN32)
                int slen = sizeof(src);
#else
                socklen_t slen = sizeof(src);
#endif
                const int nr = ::recvfrom(si, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                          reinterpret_cast<sockaddr *>(&src), &slen);
                if (nr <= 0) break;
                any_rx = true;
                if (static_cast<size_t>(nr) < sizeof(chrono::tandem::IemPacketHeader)) continue;
                chrono::tandem::IemPacketHeader ih{};
                std::memcpy(&ih, buf, sizeof(ih));
                if (ih.magic[0] != CHRONO_IEM_MAGIC_0 || ih.magic[1] != CHRONO_IEM_MAGIC_1 ||
                    ih.magic[2] != CHRONO_IEM_MAGIC_2 || ih.magic[3] != CHRONO_IEM_MAGIC_3 ||
                    ih.aux_bus != lc.iem_bus) {
                    continue;
                }
                const size_t need = sizeof(ih) + static_cast<size_t>(ih.cur_len) + static_cast<size_t>(ih.prev_len);
                if (static_cast<size_t>(nr) < need || ih.cur_len == 0u) continue;
                const uint32_t fsmp = (ih.frame_samples == 24u || ih.frame_samples == 48u || ih.frame_samples == 96u)
                                          ? ih.frame_samples : 24u;
                iem_rx_fsmp_.store(static_cast<uint8_t>(fsmp), std::memory_order_relaxed);
                iem_pkts_.fetch_add(1u, std::memory_order_relaxed);
                last_iem_rx_ns = now;
                iem_online_.store(true, std::memory_order_relaxed);

                auto emit_decoded = [&](const uint8_t *enc, size_t enc_len) -> bool {
                    ulac_frame_info_t finfo{};
                    if (ulac_decode_superframe(enc, enc_len, iem_pcm, 2u * fsmp, &finfo) != ULAC_OK ||
                        finfo.num_channels != 2u || finfo.frame_size != fsmp) {
                        return false;
                    }
                    const int32_t *l = &iem_pcm[0];
                    const int32_t *r = &iem_pcm[fsmp];
                    iem_pk_l_.store(peak_i24_to_dbfs(l, fsmp), std::memory_order_relaxed);
                    iem_pk_r_.store(peak_i24_to_dbfs(r, fsmp), std::memory_order_relaxed);
                    if (lc.on_iem_stereo) lc.on_iem_stereo(l, r, fsmp);
                    iem_frames_.fetch_add(1u, std::memory_order_relaxed);
                    return true;
                };

                if (!iem_seq_init) {
                    iem_seq_init = true;
                    iem_exp_seq  = ih.seq;
                } else {
                    const int32_t delta = static_cast<int32_t>(ih.seq - iem_exp_seq);
                    if (delta < 0) continue; /* Duplicate or out-of-order already recovered */
                    if (delta == 1) {
                        /* Single lost packet: recover frame(ih.seq - 1) seamlessly from 1+1 Twin-Tail! */
                        bool recovered = false;
                        if ((ih.flags & CHRONO_IEM_FLAG_TWIN_TAIL) != 0u && ih.prev_len > 0u) {
                            recovered = emit_decoded(buf + sizeof(ih) + ih.cur_len, ih.prev_len);
                        }
                        if (recovered) {
                            iem_healed_.fetch_add(1u, std::memory_order_relaxed);
                        } else {
                            iem_drops_.fetch_add(1u, std::memory_order_relaxed);
                            if (lc.on_iem_stereo) lc.on_iem_stereo(iem_zero, iem_zero, fsmp);
                        }
                    } else if (delta > 1) {
                        const uint32_t missed = static_cast<uint32_t>(std::min<int32_t>(delta, 32));
                        /* Recover seq-1 via Twin-Tail if available; count remaining unrecoverable burst gaps */
                        const uint32_t unrec = ((ih.flags & CHRONO_IEM_FLAG_TWIN_TAIL) != 0u && ih.prev_len > 0u)
                                                   ? (missed - 1u) : missed;
                        iem_drops_.fetch_add(unrec, std::memory_order_relaxed);
                        for (uint32_t m = 0u; m < unrec; ++m) {
                            if (lc.on_iem_stereo) lc.on_iem_stereo(iem_zero, iem_zero, fsmp);
                        }
                        if (unrec < missed) {
                            if (emit_decoded(buf + sizeof(ih) + ih.cur_len, ih.prev_len))
                                iem_healed_.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                }
                (void)emit_decoded(buf + sizeof(ih), ih.cur_len);
                iem_exp_seq = ih.seq + 1u;
            }
        }

        /* 2. Drain 1360-byte CSPL2 (:50211) 256-ch manifests -> live channel name sync */
        if (sc != kBadSock) {
            for (int iter = 0; iter < 16; ++iter) {
                sockaddr_in src{};
#if defined(_WIN32)
                int slen = sizeof(src);
#else
                socklen_t slen = sizeof(src);
#endif
                const int nr = ::recvfrom(sc, reinterpret_cast<char *>(buf), sizeof(buf), 0,
                                          reinterpret_cast<sockaddr *>(&src), &slen);
                if (nr <= 0) break;
                any_rx = true;
                chrono::tandem::Cspl2ManifestPacket mp{};
                if (!chrono::tandem::verify_cspl2_manifest(buf, static_cast<size_t>(nr), k32, req_hmac, &replay, mp)) {
                    cspl2_rej_.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                last_cspl_rx_ns = now;
                cspl2_online_.store(true, std::memory_order_relaxed);
                cspl2_rx_.fetch_add(1u, std::memory_order_relaxed);

                const uint32_t ncnt = std::min<uint32_t>(mp.name_chunk_count, 2u);
                if (ncnt > 0u) {
                    const uint32_t s0 = names_seq_.load(std::memory_order_relaxed);
                    names_seq_.store(s0 + 1u, std::memory_order_release);
                    for (uint32_t k = 0u; k < ncnt; ++k) {
                        const uint32_t ch = (static_cast<uint32_t>(mp.name_chunk_base) + k) & 255u;
                        if (mp.ch_names[k][0] != '\0') {
                            std::memcpy(names_[ch], mp.ch_names[k], 15u);
                            names_[ch][15] = '\0';
                            const uint64_t bit = 1ull << (ch & 63u);
                            if ((names_mask_[ch >> 6u] & bit) == 0ull) {
                                names_mask_[ch >> 6u] |= bit;
                                names_cnt_.fetch_add(1u, std::memory_order_relaxed);
                            }
                            if (lc.tap_block != nullptr) {
                                std::memcpy(lc.tap_block->ch_names[ch], names_[ch], 16u);
                            }
                        }
                    }
                    names_seq_.store(s0 + 2u, std::memory_order_release);
                }
            }
        }

        if (last_cspl_rx_ns > 0 && (now - last_cspl_rx_ns) > 2500000000LL) cspl2_online_.store(false, std::memory_order_relaxed);
        if (last_iem_rx_ns > 0  && (now - last_iem_rx_ns)  > 2500000000LL) iem_online_.store(false, std::memory_order_relaxed);

        if (!any_rx) {
            std::this_thread::sleep_for(std::chrono::microseconds(lc.iem_bus > 0u ? 400 : 3000));
        }
    }

    if (lc.iem_bus >= 1u && lc.iem_bus <= 16u) {
        send_iem_sub(2u);
    }
}

} /* namespace crosslink */
