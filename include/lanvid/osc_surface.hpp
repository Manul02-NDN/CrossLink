/*
 * LanVid Sovereign Binary OSC 1.0 Control Surface over UDP (:9000/:9001)
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT
 *
 * 100% sovereign MIT C++20 header-only binary OSC 1.0 parser, serializer, and address router
 * with strict zero-allocation (rt_alloc == 0) hot paths:
 *   - Supports #bundle + 64-bit NTP timetags (including nested bundles)
 *   - Supports float32 ('f'), int32 ('i'), string ('s'), and bool ('T'/'F') arguments
 *   - Routes /ch/{n}/fader, /ch/{n}/mute, /ch/{n}/solo, /tally/pgm,
 *            /cartwall/{n}/trigger, /scene/{n}/morph, and /onair
 */
#ifndef LANVID_OSC_SURFACE_HPP
#define LANVID_OSC_SURFACE_HPP

#include "lanvid/lv_tally_arb_shm.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace lanvid::surface {

constexpr uint16_t kOscDefaultRxPort    = 9000u;
constexpr uint16_t kOscDefaultTxPort    = 9001u;
constexpr uint32_t kOscMaxArgs          = 8u;
constexpr uint32_t kOscMaxPacketBytes   = 1500u;
constexpr uint64_t kOscTimetagImmediate = 1ULL;

enum class OscArgType : char {
    None   = 0,
    Int32  = 'i',
    Float  = 'f',
    String = 's',
    True   = 'T',
    False  = 'F'
};

struct OscArg {
    OscArgType       type = OscArgType::None;
    int32_t          i32  = 0;
    float            f32  = 0.0f;
    std::string_view str{};

    float as_float(float fallback = 0.0f) const noexcept {
        if (type == OscArgType::Float) return f32;
        if (type == OscArgType::Int32) return static_cast<float>(i32);
        if (type == OscArgType::True)  return 1.0f;
        if (type == OscArgType::False) return 0.0f;
        return fallback;
    }

    int32_t as_int(int32_t fallback = 0) const noexcept {
        if (type == OscArgType::Int32) return i32;
        if (type == OscArgType::Float) return static_cast<int32_t>(f32);
        if (type == OscArgType::True)  return 1;
        if (type == OscArgType::False) return 0;
        return fallback;
    }
};

struct OscMessageView {
    std::string_view                address{};
    uint64_t                        timetag   = kOscTimetagImmediate;
    std::array<OscArg, kOscMaxArgs> args{};
    uint32_t                        arg_count = 0u;
};

enum class OscRouteKind : uint8_t {
    Unknown = 0,
    ChannelFader,     /* /ch/{n}/fader */
    ChannelMute,      /* /ch/{n}/mute */
    ChannelSolo,      /* /ch/{n}/solo */
    TallyPgm,         /* /tally/pgm */
    CartwallTrigger,  /* /cartwall/{n}/trigger */
    SceneMorph,       /* /scene/{n}/morph */
    OnAir             /* /onair */
};

struct OscDispatchedEvent {
    OscRouteKind     kind      = OscRouteKind::Unknown;
    uint32_t         index     = 0u;    /* 1-based channel/pad/scene/cam index */
    float            fval      = 0.0f;  /* fader value or morph duration (sec) */
    int32_t          ival      = 0;     /* mute/solo/tally/mode int */
    std::string_view sval{};            /* optional string arg */
    uint64_t         timetag   = kOscTimetagImmediate;
};

using OscMessageFn = void (*)(const OscMessageView &msg, void *ctx);
using OscRouteFn   = void (*)(const OscDispatchedEvent &ev, void *ctx);

namespace detail {

inline uint32_t osc_read_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u)  |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t osc_read_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(osc_read_be32(p)) << 32u) |
           static_cast<uint64_t>(osc_read_be32(p + 4u));
}

inline void osc_write_be32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void osc_write_be64(uint8_t *p, uint64_t v) noexcept {
    osc_write_be32(p, static_cast<uint32_t>((v >> 32u) & 0xFFFFFFFFu));
    osc_write_be32(p + 4u, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline float osc_u32_to_f32(uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline uint32_t osc_f32_to_u32(float f) noexcept {
    uint32_t u = 0u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

inline size_t osc_align4(size_t n) noexcept {
    return (n + 3u) & ~size_t{3u};
}

inline bool osc_read_str(const uint8_t *buf, size_t len, size_t &pos, std::string_view &out) noexcept {
    if (pos >= len) return false;
    size_t end = pos;
    while (end < len && buf[end] != 0u) ++end;
    if (end >= len) return false; /* missing NUL terminator */
    out = std::string_view(reinterpret_cast<const char *>(buf + pos), end - pos);
    const size_t next = osc_align4(end + 1u);
    if (next > len) return false;
    pos = next;
    return true;
}

inline bool osc_parse_uint(std::string_view sv, uint32_t &out) noexcept {
    if (sv.empty() || sv.size() > 9u) return false;
    uint32_t v = 0u;
    for (char c : sv) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<uint32_t>(c - '0');
    }
    out = v;
    return true;
}

} /* namespace detail */

/* Zero-allocation OSC 1.0 packet builder (fixed stack/member buffer) */
class OscWriter {
public:
    OscWriter() noexcept = default;

    void reset() noexcept {
        pos_ = 0u;
        overflow_ = false;
    }

    const uint8_t *data() const noexcept { return buf_.data(); }
    size_t         size() const noexcept { return pos_; }
    bool           ok() const noexcept { return !overflow_ && pos_ > 0u; }

    bool write_string(std::string_view s) noexcept {
        const size_t padded = detail::osc_align4(s.size() + 1u);
        if (pos_ + padded > buf_.size()) { overflow_ = true; return false; }
        if (!s.empty()) std::memcpy(buf_.data() + pos_, s.data(), s.size());
        std::memset(buf_.data() + pos_ + s.size(), 0, padded - s.size());
        pos_ += padded;
        return true;
    }

    bool write_int32(int32_t v) noexcept {
        if (pos_ + 4u > buf_.size()) { overflow_ = true; return false; }
        detail::osc_write_be32(buf_.data() + pos_, static_cast<uint32_t>(v));
        pos_ += 4u;
        return true;
    }

    bool write_float(float v) noexcept {
        if (pos_ + 4u > buf_.size()) { overflow_ = true; return false; }
        detail::osc_write_be32(buf_.data() + pos_, detail::osc_f32_to_u32(v));
        pos_ += 4u;
        return true;
    }

    bool write_uint64(uint64_t v) noexcept {
        if (pos_ + 8u > buf_.size()) { overflow_ = true; return false; }
        detail::osc_write_be64(buf_.data() + pos_, v);
        pos_ += 8u;
        return true;
    }

    /* Convenience: write complete single-message OSC packets */
    bool write_message_float(std::string_view addr, float v) noexcept {
        return write_string(addr) && write_string(",f") && write_float(v);
    }

    bool write_message_int(std::string_view addr, int32_t v) noexcept {
        return write_string(addr) && write_string(",i") && write_int32(v);
    }

    bool write_message_string(std::string_view addr, std::string_view s) noexcept {
        return write_string(addr) && write_string(",s") && write_string(s);
    }

    bool write_message_int_float_str(std::string_view addr, int32_t iv, float fv, std::string_view sv) noexcept {
        return write_string(addr) && write_string(",ifs") && write_int32(iv) && write_float(fv) && write_string(sv);
    }

    /* Bundle helpers */
    bool begin_bundle(uint64_t ntp_timetag) noexcept {
        return write_string("#bundle") && write_uint64(ntp_timetag);
    }

    bool add_bundle_element(const uint8_t *elem_data, size_t elem_len) noexcept {
        if (!elem_data || elem_len == 0u || (elem_len & 3u) != 0u) { overflow_ = true; return false; }
        if (pos_ + 4u + elem_len > buf_.size()) { overflow_ = true; return false; }
        detail::osc_write_be32(buf_.data() + pos_, static_cast<uint32_t>(elem_len));
        pos_ += 4u;
        std::memcpy(buf_.data() + pos_, elem_data, elem_len);
        pos_ += elem_len;
        return true;
    }

private:
    std::array<uint8_t, kOscMaxPacketBytes> buf_{};
    size_t pos_      = 0u;
    bool   overflow_ = false;
};

class OscSurface {
public:
    OscSurface() noexcept = default;
    ~OscSurface() { close_udp(); }

    OscSurface(const OscSurface &) = delete;
    OscSurface &operator=(const OscSurface &) = delete;

    void set_message_callback(OscMessageFn fn, void *ctx) noexcept {
        msg_cb_  = fn;
        msg_ctx_ = ctx;
    }

    void set_route_callback(OscRouteFn fn, void *ctx) noexcept {
        route_cb_  = fn;
        route_ctx_ = ctx;
    }

    void attach_tally_shm(LvTallyArbShm *shm, uint32_t pid = 0u) noexcept {
        tally_shm_ = shm;
        tally_pid_ = pid;
    }

    /* Zero-alloc OSC 1.0 message parser (single message) */
    static bool parse_message(const uint8_t *data, size_t len, uint64_t timetag, OscMessageView &out) noexcept {
        if (!data || len < 4u || (len & 3u) != 0u) return false;
        out = OscMessageView{};
        out.timetag = timetag;

        size_t pos = 0u;
        if (!detail::osc_read_str(data, len, pos, out.address)) return false;
        if (out.address.empty() || out.address[0] != '/') return false;

        std::string_view tags{};
        if (!detail::osc_read_str(data, len, pos, tags)) return false;
        if (tags.empty() || tags[0] != ',') return false;

        for (size_t i = 1u; i < tags.size() && out.arg_count < kOscMaxArgs; ++i) {
            const char t = tags[i];
            OscArg &a = out.args[out.arg_count];
            if (t == 'i') {
                if (pos + 4u > len) return false;
                a.type = OscArgType::Int32;
                a.i32 = static_cast<int32_t>(detail::osc_read_be32(data + pos));
                pos += 4u;
                ++out.arg_count;
            } else if (t == 'f') {
                if (pos + 4u > len) return false;
                a.type = OscArgType::Float;
                a.f32 = detail::osc_u32_to_f32(detail::osc_read_be32(data + pos));
                pos += 4u;
                ++out.arg_count;
            } else if (t == 's') {
                std::string_view sv{};
                if (!detail::osc_read_str(data, len, pos, sv)) return false;
                a.type = OscArgType::String;
                a.str = sv;
                ++out.arg_count;
            } else if (t == 'T') {
                a.type = OscArgType::True;
                a.i32 = 1;
                a.f32 = 1.0f;
                ++out.arg_count;
            } else if (t == 'F') {
                a.type = OscArgType::False;
                a.i32 = 0;
                a.f32 = 0.0f;
                ++out.arg_count;
            } else {
                return false;
            }
        }
        return true;
    }

    /* Zero-alloc OSC 1.0 packet parser supporting #bundle + 64-bit NTP timetags + nested bundles */
    uint32_t parse_packet(const uint8_t *data, size_t len, uint64_t now_ns = 0u, uint32_t depth = 0u) noexcept {
        if (!data || len < 4u || (len & 3u) != 0u || depth > 4u) return 0u;

        /* Check for #bundle\0 (8 bytes) + 8-byte NTP timetag = 16 bytes minimum */
        if (len >= 16u && std::memcmp(data, "#bundle\0", 8u) == 0) {
            const uint64_t timetag = detail::osc_read_be64(data + 8u);
            last_bundle_timetag_ = timetag;
            size_t pos = 16u;
            uint32_t dispatched = 0u;
            while (pos + 4u <= len) {
                const uint32_t elem_size = detail::osc_read_be32(data + pos);
                pos += 4u;
                if (elem_size == 0u || (elem_size & 3u) != 0u || pos + elem_size > len) break;
                if (elem_size >= 16u && std::memcmp(data + pos, "#bundle\0", 8u) == 0) {
                    dispatched += parse_packet(data + pos, elem_size, now_ns, depth + 1u);
                } else {
                    OscMessageView msg{};
                    if (parse_message(data + pos, elem_size, timetag, msg)) {
                        dispatch_message(msg, now_ns);
                        ++dispatched;
                    }
                }
                pos += elem_size;
            }
            return dispatched;
        }

        OscMessageView msg{};
        if (!parse_message(data, len, kOscTimetagImmediate, msg)) return 0u;
        dispatch_message(msg, now_ns);
        return 1u;
    }

    /* Route an OscMessageView to broadcast event (zero allocation) */
    static OscDispatchedEvent route_message(const OscMessageView &msg) noexcept {
        OscDispatchedEvent ev{};
        ev.timetag = msg.timetag;
        if (msg.arg_count > 0u) {
            ev.fval = msg.args[0].as_float();
            ev.ival = msg.args[0].as_int();
            if (msg.args[0].type == OscArgType::String) ev.sval = msg.args[0].str;
        }
        const std::string_view a = msg.address;

        if (a == "/tally/pgm") {
            ev.kind = OscRouteKind::TallyPgm;
            ev.index = (ev.ival > 0) ? static_cast<uint32_t>(ev.ival) : 0u;
            return ev;
        }
        if (a == "/onair") {
            ev.kind = OscRouteKind::OnAir;
            return ev;
        }

        /* /ch/{n}/fader | /ch/{n}/mute | /ch/{n}/solo */
        if (a.size() > 4u && a.substr(0, 4) == "/ch/") {
            const size_t slash = a.find('/', 4u);
            if (slash != std::string_view::npos) {
                uint32_t ch = 0u;
                if (detail::osc_parse_uint(a.substr(4u, slash - 4u), ch)) {
                    const std::string_view tail = a.substr(slash);
                    ev.index = ch;
                    if (tail == "/fader")      { ev.kind = OscRouteKind::ChannelFader; return ev; }
                    else if (tail == "/mute")  { ev.kind = OscRouteKind::ChannelMute;  return ev; }
                    else if (tail == "/solo")  { ev.kind = OscRouteKind::ChannelSolo;  return ev; }
                }
            }
        }

        /* /cartwall/{n}/trigger */
        if (a.size() > 10u && a.substr(0, 10) == "/cartwall/") {
            const size_t slash = a.find('/', 10u);
            if (slash != std::string_view::npos) {
                uint32_t pad = 0u;
                if (detail::osc_parse_uint(a.substr(10u, slash - 10u), pad) && a.substr(slash) == "/trigger") {
                    ev.kind = OscRouteKind::CartwallTrigger;
                    ev.index = pad;
                    return ev;
                }
            }
        }

        /* /scene/{n}/morph */
        if (a.size() > 7u && a.substr(0, 7) == "/scene/") {
            const size_t slash = a.find('/', 7u);
            if (slash != std::string_view::npos) {
                uint32_t sc = 0u;
                if (detail::osc_parse_uint(a.substr(7u, slash - 7u), sc) && a.substr(slash) == "/morph") {
                    ev.kind = OscRouteKind::SceneMorph;
                    ev.index = sc;
                    return ev;
                }
            }
        }

        return ev;
    }

    /* Native OS non-blocking UDP socket (bind_port == 0 => OS ephemeral port) */
    bool open_udp(uint16_t bind_port = kOscDefaultRxPort, const char *bind_ip = "127.0.0.1") noexcept {
        close_udp();
#if defined(_WIN32)
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        wsa_started_ = true;
        SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) { close_udp(); return false; }
        u_long nb = 1u;
        ioctlsocket(s, FIONBIO, &nb);
#else
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return false;
        int fl = ::fcntl(s, F_GETFL, 0);
        if (fl >= 0) ::fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(bind_port);
        if (!bind_ip || bind_ip[0] == '\0') {
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
        } else {
            inet_pton(AF_INET, bind_ip, &sa.sin_addr);
        }
        if (::bind(s, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa)) != 0) {
#if defined(_WIN32)
            closesocket(s);
#else
            ::close(s);
#endif
            close_udp();
            return false;
        }
        sockaddr_in bound{};
#if defined(_WIN32)
        int blen = static_cast<int>(sizeof(bound));
#else
        socklen_t blen = sizeof(bound);
#endif
        if (::getsockname(s, reinterpret_cast<sockaddr *>(&bound), &blen) == 0) {
            bound_port_ = ntohs(bound.sin_port);
        }
        sock_ = static_cast<intptr_t>(s);
        return true;
    }

    void close_udp() noexcept {
        if (sock_ != -1) {
#if defined(_WIN32)
            closesocket(static_cast<SOCKET>(sock_));
#else
            ::close(static_cast<int>(sock_));
#endif
            sock_ = -1;
        }
        bound_port_ = 0u;
#if defined(_WIN32)
        if (wsa_started_) {
            WSACleanup();
            wsa_started_ = false;
        }
#endif
    }

    bool send_udp(const uint8_t *data, size_t len, const char *dst_ip, uint16_t dst_port = kOscDefaultTxPort) noexcept {
        if (sock_ == -1 || !data || len == 0u || !dst_ip) return false;
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dst_port);
        if (inet_pton(AF_INET, dst_ip, &sa.sin_addr) != 1) return false;
#if defined(_WIN32)
        const int sent = ::sendto(static_cast<SOCKET>(sock_), reinterpret_cast<const char *>(data),
                                  static_cast<int>(len), 0, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa));
        return sent == static_cast<int>(len);
#else
        const ssize_t sent = ::sendto(static_cast<int>(sock_), data, len, 0,
                                      reinterpret_cast<const sockaddr *>(&sa), sizeof(sa));
        return sent == static_cast<ssize_t>(len);
#endif
    }

    /* Poll non-blocking UDP socket (zero allocation) */
    uint32_t poll_udp(uint64_t now_ns = 0u) noexcept {
        if (sock_ == -1) return 0u;
        uint32_t total = 0u;
        for (int iter = 0; iter < 16; ++iter) {
            sockaddr_in from{};
#if defined(_WIN32)
            int flen = static_cast<int>(sizeof(from));
            const int n = ::recvfrom(static_cast<SOCKET>(sock_), reinterpret_cast<char *>(rx_buf_.data()),
                                     static_cast<int>(rx_buf_.size()), 0, reinterpret_cast<sockaddr *>(&from), &flen);
#else
            socklen_t flen = sizeof(from);
            const ssize_t n = ::recvfrom(static_cast<int>(sock_), rx_buf_.data(),
                                         rx_buf_.size(), 0, reinterpret_cast<sockaddr *>(&from), &flen);
#endif
            if (n <= 0) break;
            total += parse_packet(rx_buf_.data(), static_cast<size_t>(n), now_ns);
        }
        return total;
    }

    uint16_t bound_port() const noexcept { return bound_port_; }
    uint64_t rx_messages() const noexcept { return rx_msgs_.load(std::memory_order_relaxed); }
    uint64_t last_bundle_timetag() const noexcept { return last_bundle_timetag_; }

private:
    void dispatch_message(const OscMessageView &msg, uint64_t now_ns) noexcept {
        rx_msgs_.fetch_add(1u, std::memory_order_relaxed);
        if (msg_cb_) msg_cb_(msg, msg_ctx_);
        const OscDispatchedEvent ev = route_message(msg);
        if (ev.kind == OscRouteKind::TallyPgm && tally_shm_ && ev.index >= 1u && ev.index <= LV_TALLY_MAX_STREAMS) {
            uint8_t tallies[LV_TALLY_MAX_STREAMS]{};
            tallies[ev.index - 1u] = static_cast<uint8_t>(LV_TALLY_PROGRAM);
            ++tally_epoch_;
            const uint64_t hb = (now_ns != 0u) ? now_ns : (tally_epoch_ * 1000000ULL);
            lv_tally_arb_write_controller(tally_shm_, LV_TALLY_CTRL_MANUAL, tally_epoch_, hb, tally_pid_, tallies);
        }
        if (route_cb_) route_cb_(ev, route_ctx_);
    }

    OscMessageFn   msg_cb_    = nullptr;
    void          *msg_ctx_   = nullptr;
    OscRouteFn     route_cb_  = nullptr;
    void          *route_ctx_ = nullptr;
    LvTallyArbShm *tally_shm_ = nullptr;
    uint32_t       tally_pid_ = 0u;
    uint64_t       tally_epoch_ = 0u;

    intptr_t sock_        = -1;
    uint16_t bound_port_  = 0u;
#if defined(_WIN32)
    bool     wsa_started_ = false;
#endif
    uint64_t last_bundle_timetag_ = 0u;
    std::atomic<uint64_t> rx_msgs_{0u};
    std::array<uint8_t, kOscMaxPacketBytes> rx_buf_{};
};

} /* namespace lanvid::surface */
#endif /* LANVID_OSC_SURFACE_HPP */
