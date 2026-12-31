/*
 * CrossLink control datagrams ("CLNK"), sent on the media socket next to the ULAC-256 datagrams:
 *   SESSION  TX -> RX every 250 ms: stream geometry, so the receiver configures itself (one-click connect)
 *   BYE      TX -> RX at stop
 *   PING     TX -> RX every 50 ms, PONG back: RTT
 * and the discovery beacon (UDP 50300, broadcast): node name, address, port, mode, channels.
 * All fields little-endian.
 */
#ifndef CROSSLINK_PROTOCOL_HPP
#define CROSSLINK_PROTOCOL_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace crosslink::proto {

constexpr uint8_t  kMagic[4] = { 'C', 'L', 'N', 'K' };
constexpr uint8_t  kVersion = 2u;
constexpr uint16_t kDiscoveryPort = 50300u;

enum Type : uint8_t { kSession = 1, kBye = 2, kPing = 3, kPong = 4, kBeacon = 5 };

struct Session {
    uint16_t channels;
    uint16_t frame_size;
    uint32_t sample_rate;
    uint8_t  profile;
    uint8_t  fec;
    uint8_t  transport;
    uint8_t  test_signal;
    uint8_t  verify_ok;     /* the stream is the unmodified test generator: the receiver can verify it */
    uint8_t  bit_depth;
    uint32_t stream_id;
    uint32_t session_id;
    uint64_t seq_base;
};
constexpr size_t kSessionBytes = 6 + 2 + 2 + 4 + 6 + 4 + 4 + 8;

struct Ping {
    uint32_t seq;
    int64_t  t1_ns;
    int64_t  t2_ns; /* receiver time (PONG) */
};
constexpr size_t kPingBytes = 6 + 4 + 8 + 8;

struct Beacon {
    char     name[32];
    uint16_t port;
    uint8_t  mode;
    uint16_t channels;
    uint32_t node_id;
    /* Optional 52-byte Quick-Air extension ("QA" magic at offset 47, 99 bytes total) */
    uint8_t  on_air_streaming = 0u;
    uint8_t  source_kind = 0u;
    char     source_title[48] = {};
};
constexpr size_t kBeaconBytes = 6 + 32 + 2 + 1 + 2 + 4;
constexpr size_t kBeaconExtBytes = kBeaconBytes + 52u;

inline void put16(uint8_t *p, uint16_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
inline void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
inline uint16_t get16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t get32(const uint8_t *p) { uint32_t v = 0u; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
inline uint64_t get64(const uint8_t *p) { uint64_t v = 0u; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }

inline size_t head(uint8_t *p, Type t) { std::memcpy(p, kMagic, 4); p[4] = t; p[5] = kVersion; return 6u; }
inline bool   is_clnk(const uint8_t *p, size_t n) { return n >= 6u && std::memcmp(p, kMagic, 4) == 0 && p[5] == kVersion; }
inline Type   type_of(const uint8_t *p) { return static_cast<Type>(p[4]); }

inline size_t write_session(uint8_t *p, const Session &s) {
    size_t o = head(p, kSession);
    put16(p + o, s.channels); o += 2; put16(p + o, s.frame_size); o += 2; put32(p + o, s.sample_rate); o += 4;
    p[o++] = s.profile; p[o++] = s.fec; p[o++] = s.transport; p[o++] = s.test_signal; p[o++] = s.verify_ok; p[o++] = s.bit_depth;
    put32(p + o, s.stream_id); o += 4; put32(p + o, s.session_id); o += 4; put64(p + o, s.seq_base); o += 8;
    return o;
}
inline bool read_session(const uint8_t *p, size_t n, Session &s) {
    if (!is_clnk(p, n) || type_of(p) != kSession || n < kSessionBytes) return false;
    size_t o = 6;
    s.channels = get16(p + o); o += 2; s.frame_size = get16(p + o); o += 2; s.sample_rate = get32(p + o); o += 4;
    s.profile = p[o++]; s.fec = p[o++]; s.transport = p[o++]; s.test_signal = p[o++]; s.verify_ok = p[o++]; s.bit_depth = p[o++];
    s.stream_id = get32(p + o); o += 4; s.session_id = get32(p + o); o += 4; s.seq_base = get64(p + o);
    return s.channels >= 1u && s.channels <= 256u &&
           (s.frame_size == 24u || s.frame_size == 32u || s.frame_size == 48u || s.frame_size == 96u || s.frame_size == 192u) &&
           (s.sample_rate == 48000u || s.sample_rate == 96000u);
}

inline size_t write_bye(uint8_t *p, uint32_t session_id) { size_t o = head(p, kBye); put32(p + o, session_id); return o + 4u; }
inline bool   read_bye(const uint8_t *p, size_t n, uint32_t &session_id) {
    if (!is_clnk(p, n) || type_of(p) != kBye || n < 10u) return false;
    session_id = get32(p + 6);
    return true;
}

inline size_t write_ping(uint8_t *p, Type t, const Ping &g) {
    size_t o = head(p, t);
    put32(p + o, g.seq); o += 4; put64(p + o, static_cast<uint64_t>(g.t1_ns)); o += 8; put64(p + o, static_cast<uint64_t>(g.t2_ns)); o += 8;
    return o;
}
inline bool read_ping(const uint8_t *p, size_t n, Type t, Ping &g) {
    if (!is_clnk(p, n) || type_of(p) != t || n < kPingBytes) return false;
    g.seq = get32(p + 6); g.t1_ns = static_cast<int64_t>(get64(p + 10)); g.t2_ns = static_cast<int64_t>(get64(p + 18));
    return true;
}

inline size_t write_beacon(uint8_t *p, const Beacon &b) {
    size_t o = head(p, kBeacon);
    std::memcpy(p + o, b.name, 32); o += 32; put16(p + o, b.port); o += 2; p[o++] = b.mode; put16(p + o, b.channels); o += 2;
    put32(p + o, b.node_id); o += 4;
    return o;
}
inline bool read_beacon(const uint8_t *p, size_t n, Beacon &b) {
    if (!is_clnk(p, n) || type_of(p) != kBeacon || n < kBeaconBytes) return false;
    size_t o = 6;
    std::memcpy(b.name, p + o, 32); b.name[31] = '\0'; o += 32; b.port = get16(p + o); o += 2; b.mode = p[o++];
    b.channels = get16(p + o); o += 2; b.node_id = get32(p + o); o += 4;
    b.on_air_streaming = 0u;
    b.source_kind = 0u;
    std::memset(b.source_title, 0, sizeof(b.source_title));
    if (n >= kBeaconExtBytes && p[o] == 'Q' && p[o + 1u] == 'A') {
        b.on_air_streaming = p[o + 2u];
        b.source_kind = p[o + 3u];
        std::memcpy(b.source_title, p + o + 4u, 48u);
        b.source_title[47] = '\0';
    }
    return true;
}

} /* namespace crosslink::proto */
#endif
