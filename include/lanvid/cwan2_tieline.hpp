/*
 * CrossLink WAN Tie-Line (CWAN2) — Direct P2P Encrypted Audio Trunk
 * Copyright (c) 2026 CrossLink / ChronoOS Project. MIT License.
 *
 * 100% Sovereign MIT C++20 (0 OpenSSL, 0 libsodium, 0 third-party STUN/FEC):
 *   - RFC 8439 ChaCha20-Poly1305 AEAD per UDP packet
 *   - Monotonic 64-bit nonce + sliding anti-replay window (rejects tamper & replay)
 *   - Minimal RFC 5389 STUN Binding Request / Response parser & builder (XOR-MAPPED-ADDRESS)
 *   - Adaptive audio tiering (ulac256 L1..L3 + PCM16 fallback)
 *   - Fixed-buffer XOR-FEC (single-packet loss recovery per K-packet block, rt_alloc == 0)
 *   - Adaptive jitter buffer (rt_alloc == 0)
 */
#pragma once

#include "lanvid/cwan2_crypto.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lanvid::cwan2 {

inline constexpr uint32_t kCwan2Magic         = 0x324E5743u; /* "CWN2" LE */
inline constexpr uint8_t  kCwan2Version       = 2u;
inline constexpr size_t   kCwan2HeaderBytes   = 24u;
inline constexpr size_t   kCwan2MaxPayload    = 1360u;       /* Fits cleanly inside 1472B WAN MTU */
inline constexpr size_t   kCwan2MaxPacket     = kCwan2HeaderBytes + kCwan2MaxPayload + kTagBytes;

inline constexpr uint8_t  kFlagAudio          = 0x01u;
inline constexpr uint8_t  kFlagFecParity      = 0x02u;
inline constexpr uint8_t  kFlagKeepalive      = 0x04u;

enum class AudioTier : uint8_t {
    kUlacL1_Lossless   = 0u,
    kUlacL2_Studio     = 1u,
    kUlacL3_WanCompact = 2u,
    kPcm16Fallback     = 3u
};

enum class RxResult : uint8_t {
    kAudioBuffered     = 0u,
    kFecParityStored   = 1u,
    kFecRecoveredAudio = 2u,
    kKeepalive         = 3u,
    kStunResponse      = 4u,
    kErrMalformed      = 10u,
    kErrAuthFailed     = 11u,
    kErrReplay         = 12u,
    kErrBufferFull     = 13u
};

/* =========================================================================
 * 1. Minimal RFC 5389 STUN Binding Request / Response Codec (rt_alloc == 0)
 * ========================================================================= */
struct StunMappedAddress {
    bool     valid    = false;
    uint8_t  family   = 0u; /* 0x01 = IPv4 */
    uint16_t port     = 0u; /* host byte order */
    uint32_t ipv4_be  = 0u; /* network byte order (e.g. 0xCB007105 = 203.0.113.5) */
};

class StunCodec {
public:
    static constexpr uint16_t kMsgBindingRequest  = 0x0001u;
    static constexpr uint16_t kMsgBindingResponse = 0x0101u;
    static constexpr uint32_t kMagicCookie        = 0x2112A442u;
    static constexpr uint16_t kAttrMappedAddress  = 0x0001u;
    static constexpr uint16_t kAttrXorMappedAddr  = 0x0020u;
    static constexpr size_t   kHeaderBytes        = 20u;

    static bool is_stun_packet(const uint8_t *buf, size_t len) noexcept {
        if (!buf || len < kHeaderBytes) return false;
        /* RFC 5389 §6: top 2 bits of first byte MUST be 00, bytes 4..7 == magic cookie */
        if ((buf[0] & 0xC0u) != 0u) return false;
        return load32_be(buf + 4) == kMagicCookie;
    }

    static size_t build_binding_request(const uint8_t txn_id[12],
                                        uint8_t *out,
                                        size_t out_cap) noexcept {
        if (!txn_id || !out || out_cap < kHeaderBytes) return 0u;
        store16_be(out + 0, kMsgBindingRequest);
        store16_be(out + 2, 0u); /* Message length = 0 */
        store32_be(out + 4, kMagicCookie);
        std::memcpy(out + 8, txn_id, 12u);
        return kHeaderBytes;
    }

    /* Builds an RFC 5389 Binding Success Response with XOR-MAPPED-ADDRESS (IPv4) */
    static size_t build_binding_response_ipv4(const uint8_t txn_id[12],
                                              uint32_t ipv4_be,
                                              uint16_t port_host,
                                              uint8_t *out,
                                              size_t out_cap) noexcept {
        constexpr size_t kAttrTotal = 12u; /* 4B attr hdr + 8B IPv4 XOR-MAPPED-ADDRESS */
        if (!txn_id || !out || out_cap < kHeaderBytes + kAttrTotal) return 0u;

        store16_be(out + 0, kMsgBindingResponse);
        store16_be(out + 2, static_cast<uint16_t>(kAttrTotal));
        store32_be(out + 4, kMagicCookie);
        std::memcpy(out + 8, txn_id, 12u);

        uint8_t *a = out + kHeaderBytes;
        store16_be(a + 0, kAttrXorMappedAddr);
        store16_be(a + 2, 8u);
        a[4] = 0u;    /* Reserved */
        a[5] = 0x01u; /* IPv4 */
        const uint16_t xport = static_cast<uint16_t>(port_host ^ static_cast<uint16_t>(kMagicCookie >> 16u));
        const uint32_t xaddr = ipv4_be ^ kMagicCookie;
        store16_be(a + 6, xport);
        store32_be(a + 8, xaddr);
        return kHeaderBytes + kAttrTotal;
    }

    static bool parse_binding_response(const uint8_t *buf,
                                       size_t len,
                                       const uint8_t expected_txn_id[12],
                                       StunMappedAddress &out_addr) noexcept {
        out_addr = StunMappedAddress{};
        if (!is_stun_packet(buf, len)) return false;

        const uint16_t msg_type = load16_be(buf + 0);
        const uint16_t msg_len  = load16_be(buf + 2);
        if (msg_type != kMsgBindingResponse) return false;
        if (static_cast<size_t>(msg_len) + kHeaderBytes > len) return false;
        if (expected_txn_id && std::memcmp(buf + 8, expected_txn_id, 12u) != 0) return false;

        StunMappedAddress fallback_mapped{};
        size_t pos = kHeaderBytes;
        const size_t end = kHeaderBytes + msg_len;

        while (pos + 4u <= end) {
            const uint16_t attr_type = load16_be(buf + pos);
            const uint16_t attr_len  = load16_be(buf + pos + 2);
            pos += 4u;
            if (pos + attr_len > end) break;

            if (attr_type == kAttrXorMappedAddr && attr_len >= 8u && buf[pos + 1] == 0x01u) {
                const uint16_t xport = load16_be(buf + pos + 2);
                const uint32_t xaddr = load32_be(buf + pos + 4);
                out_addr.valid   = true;
                out_addr.family  = 0x01u;
                out_addr.port    = static_cast<uint16_t>(xport ^ static_cast<uint16_t>(kMagicCookie >> 16u));
                out_addr.ipv4_be = xaddr ^ kMagicCookie;
                return true;
            }
            if (attr_type == kAttrMappedAddress && attr_len >= 8u && buf[pos + 1] == 0x01u) {
                fallback_mapped.valid   = true;
                fallback_mapped.family  = 0x01u;
                fallback_mapped.port    = load16_be(buf + pos + 2);
                fallback_mapped.ipv4_be = load32_be(buf + pos + 4);
            }

            /* Attributes are padded to 4-byte boundary */
            const size_t padded = (static_cast<size_t>(attr_len) + 3u) & ~size_t(3u);
            if (pos + padded > end) break;
            pos += padded;
        }

        if (fallback_mapped.valid) {
            out_addr = fallback_mapped;
            return true;
        }
        return false;
    }

private:
    static uint16_t load16_be(const uint8_t *p) noexcept {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
    }
    static uint32_t load32_be(const uint8_t *p) noexcept {
        return (static_cast<uint32_t>(p[0]) << 24u) |
               (static_cast<uint32_t>(p[1]) << 16u) |
               (static_cast<uint32_t>(p[2]) << 8u)  |
               static_cast<uint32_t>(p[3]);
    }
    static void store16_be(uint8_t *p, uint16_t v) noexcept {
        p[0] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        p[1] = static_cast<uint8_t>(v & 0xFFu);
    }
    static void store32_be(uint8_t *p, uint32_t v) noexcept {
        p[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        p[3] = static_cast<uint8_t>(v & 0xFFu);
    }
};

/* =========================================================================
 * 2. Monotonic 64-bit Nonce Anti-Replay Sliding Window (64-packet window)
 * ========================================================================= */
class AntiReplayWindow {
public:
    static constexpr uint64_t kWindowSize = 64u;

    void reset() noexcept {
        initialized_ = false;
        max_seq_     = 0u;
        bitmap_      = 0u;
    }

    /* Non-mutating pre-check before AEAD verify */
    bool is_acceptable(uint64_t seq) const noexcept {
        if (seq == 0u) return false;
        if (!initialized_) return true;
        if (seq > max_seq_) return true;
        const uint64_t diff = max_seq_ - seq;
        if (diff >= kWindowSize) return false;
        return ((bitmap_ >> diff) & 1ull) == 0ull;
    }

    /* Commit sequence ONLY AFTER Poly1305 AEAD verification succeeds */
    bool accept(uint64_t seq) noexcept {
        if (!is_acceptable(seq)) return false;
        if (!initialized_) {
            initialized_ = true;
            max_seq_     = seq;
            bitmap_      = 1ull;
            return true;
        }
        if (seq > max_seq_) {
            const uint64_t shift = seq - max_seq_;
            if (shift >= kWindowSize) {
                bitmap_ = 1ull;
            } else {
                bitmap_ = (bitmap_ << shift) | 1ull;
            }
            max_seq_ = seq;
            return true;
        }
        const uint64_t diff = max_seq_ - seq;
        bitmap_ |= (1ull << diff);
        return true;
    }

    uint64_t max_seq() const noexcept { return max_seq_; }
    bool initialized() const noexcept { return initialized_; }

private:
    bool     initialized_ = false;
    uint64_t max_seq_     = 0u;
    uint64_t bitmap_      = 0u;
};

/* =========================================================================
 * 3. CWAN2 Wire Header (24 bytes, authenticated as AEAD AAD)
 * ========================================================================= */
struct Cwan2Header {
    uint32_t  magic           = kCwan2Magic;
    uint8_t   version         = kCwan2Version;
    uint8_t   flags           = kFlagAudio;
    AudioTier tier            = AudioTier::kUlacL1_Lossless;
    uint8_t   channels        = 2u;
    uint64_t  seq             = 0u;
    uint32_t  fec_group_id    = 0u;
    uint8_t   fec_group_index = 0u;
    uint8_t   fec_group_size  = 4u;
    uint16_t  payload_len     = 0u;

    void serialize(uint8_t out[kCwan2HeaderBytes]) const noexcept {
        detail::store32_le(out + 0, magic);
        out[4] = version;
        out[5] = flags;
        out[6] = static_cast<uint8_t>(tier);
        out[7] = channels;
        detail::store64_le(out + 8, seq);
        detail::store32_le(out + 16, fec_group_id);
        out[20] = fec_group_index;
        out[21] = fec_group_size;
        out[22] = static_cast<uint8_t>(payload_len & 0xFFu);
        out[23] = static_cast<uint8_t>((payload_len >> 8u) & 0xFFu);
    }

    static bool deserialize(const uint8_t in[kCwan2HeaderBytes], Cwan2Header &h) noexcept {
        h.magic = detail::load32_le(in + 0);
        h.version = in[4];
        if (h.magic != kCwan2Magic || h.version != kCwan2Version) return false;
        h.flags           = in[5];
        h.tier            = static_cast<AudioTier>(in[6]);
        h.channels        = in[7];
        h.seq             = static_cast<uint64_t>(detail::load32_le(in + 8)) |
                            (static_cast<uint64_t>(detail::load32_le(in + 12)) << 32u);
        h.fec_group_id    = detail::load32_le(in + 16);
        h.fec_group_index = in[20];
        h.fec_group_size  = in[21];
        h.payload_len     = static_cast<uint16_t>(in[22] | (static_cast<uint16_t>(in[23]) << 8u));
        return h.payload_len <= kCwan2MaxPayload;
    }
};

inline void derive_nonce(uint32_t session_salt, uint64_t seq, uint8_t out_nonce[kNonceBytes]) noexcept {
    detail::store32_le(out_nonce + 0, session_salt);
    detail::store64_le(out_nonce + 4, seq);
}

/* =========================================================================
 * 4. Zero-Alloc XOR-FEC Encoder & Decoder (Single-Packet Loss Recovery)
 * ========================================================================= */
class XorFecEncoder {
public:
    static constexpr uint8_t kMaxGroupSize = 8u;

    explicit XorFecEncoder(uint8_t group_size = 4u) noexcept
        : group_size_(clamp_k(group_size)) {
        reset();
    }

    void reset(uint8_t group_size = 0u) noexcept {
        if (group_size > 0u) group_size_ = clamp_k(group_size);
        group_id_   = 1u;
        count_      = 0u;
        xor_len_    = 0u;
        max_len_    = 0u;
        std::memset(parity_, 0, sizeof(parity_));
    }

    /* Feeds one data packet into current FEC group; returns true when parity is ready */
    bool push_data(const uint8_t *payload,
                   uint16_t len,
                   uint32_t &out_group_id,
                   uint8_t &out_index,
                   uint8_t &out_group_size) noexcept {
        if (count_ == 0u) {
            xor_len_ = 0u;
            max_len_ = 0u;
            std::memset(parity_, 0, sizeof(parity_));
        }

        out_group_id   = group_id_;
        out_index      = count_;
        out_group_size = group_size_;

        const uint16_t clamped = (len > kCwan2MaxPayload - 2u) ? static_cast<uint16_t>(kCwan2MaxPayload - 2u) : len;
        xor_len_ ^= clamped;
        if (clamped > max_len_) max_len_ = clamped;
        for (uint16_t i = 0u; i < clamped; ++i) {
            parity_[i] ^= payload[i];
        }

        ++count_;
        return count_ >= group_size_;
    }

    /* Emits parity payload (2B xor_len + max_len_ XOR bytes) and advances group_id */
    uint16_t emit_parity(uint8_t *out_buf, size_t out_cap, uint32_t &out_group_id) noexcept {
        const uint16_t total = static_cast<uint16_t>(2u + max_len_);
        if (!out_buf || out_cap < total) return 0u;
        out_group_id = group_id_;
        out_buf[0] = static_cast<uint8_t>(xor_len_ & 0xFFu);
        out_buf[1] = static_cast<uint8_t>((xor_len_ >> 8u) & 0xFFu);
        if (max_len_ > 0u) {
            std::memcpy(out_buf + 2u, parity_, max_len_);
        }
        ++group_id_;
        count_   = 0u;
        xor_len_ = 0u;
        max_len_ = 0u;
        std::memset(parity_, 0, sizeof(parity_));
        return total;
    }

    uint8_t group_size() const noexcept { return group_size_; }

private:
    static uint8_t clamp_k(uint8_t k) noexcept {
        return (k < 2u) ? 2u : (k > kMaxGroupSize ? kMaxGroupSize : k);
    }

    uint8_t  group_size_ = 4u;
    uint32_t group_id_   = 1u;
    uint8_t  count_      = 0u;
    uint16_t xor_len_    = 0u;
    uint16_t max_len_    = 0u;
    uint8_t  parity_[kCwan2MaxPayload]{};
};

class XorFecDecoder {
public:
    static constexpr size_t kGroupSlots = 8u;

    struct RecoveredPacket {
        bool      valid = false;
        uint64_t  seq   = 0u;
        AudioTier tier  = AudioTier::kUlacL1_Lossless;
        uint8_t   channels = 2u;
        uint16_t  len   = 0u;
        uint8_t   data[kCwan2MaxPayload]{};
    };

    void reset() noexcept {
        for (auto &g : groups_) g.reset();
    }

    void ingest_data(uint32_t group_id,
                     uint8_t index,
                     uint8_t group_size,
                     uint64_t seq,
                     AudioTier tier,
                     uint8_t channels,
                     const uint8_t *payload,
                     uint16_t len,
                     RecoveredPacket &out_rec) noexcept {
        out_rec.valid = false;
        if (group_size < 2u || group_size > XorFecEncoder::kMaxGroupSize || index >= group_size) return;

        Group &g = acquire_group(group_id, group_size);
        const uint8_t bit = static_cast<uint8_t>(1u << index);
        if ((g.present_mask & bit) != 0u) return;

        g.present_mask |= bit;
        g.data_received++;
        g.tier     = tier;
        g.channels = channels;
        /* Base sequence of index 0 in this group */
        if (seq >= index) g.base_seq = seq - index;

        const uint16_t clamped = (len > kCwan2MaxPayload - 2u) ? static_cast<uint16_t>(kCwan2MaxPayload - 2u) : len;
        g.xor_len ^= clamped;
        if (clamped > g.max_len) g.max_len = clamped;
        for (uint16_t i = 0u; i < clamped; ++i) {
            g.xor_data[i] ^= payload[i];
        }

        try_recover(g, out_rec);
    }

    void ingest_parity(uint32_t group_id,
                       uint8_t group_size,
                       const uint8_t *parity_payload,
                       uint16_t len,
                       RecoveredPacket &out_rec) noexcept {
        out_rec.valid = false;
        if (group_size < 2u || group_size > XorFecEncoder::kMaxGroupSize || len < 2u) return;

        Group &g = acquire_group(group_id, group_size);
        if (g.has_parity) return;
        g.has_parity = true;

        const uint16_t parity_xor_len = static_cast<uint16_t>(parity_payload[0] |
                                                              (static_cast<uint16_t>(parity_payload[1]) << 8u));
        const uint16_t body_len = static_cast<uint16_t>(len - 2u);
        g.xor_len ^= parity_xor_len;
        if (body_len > g.max_len) g.max_len = body_len;
        for (uint16_t i = 0u; i < body_len; ++i) {
            g.xor_data[i] ^= parity_payload[2u + i];
        }

        try_recover(g, out_rec);
    }

private:
    struct Group {
        bool      active        = false;
        bool      has_parity    = false;
        bool      recovered     = false;
        uint32_t  group_id      = 0u;
        uint8_t   group_size    = 0u;
        uint8_t   present_mask  = 0u;
        uint8_t   data_received = 0u;
        uint64_t  base_seq      = 0u;
        AudioTier tier          = AudioTier::kUlacL1_Lossless;
        uint8_t   channels      = 2u;
        uint16_t  xor_len       = 0u;
        uint16_t  max_len       = 0u;
        uint8_t   xor_data[kCwan2MaxPayload]{};

        void reset() noexcept {
            active        = false;
            has_parity    = false;
            recovered     = false;
            group_id      = 0u;
            group_size    = 0u;
            present_mask  = 0u;
            data_received = 0u;
            base_seq      = 0u;
            xor_len       = 0u;
            max_len       = 0u;
            std::memset(xor_data, 0, sizeof(xor_data));
        }
    };

    Group &acquire_group(uint32_t group_id, uint8_t group_size) noexcept {
        Group &slot = groups_[group_id % kGroupSlots];
        if (!slot.active || slot.group_id != group_id) {
            slot.reset();
            slot.active     = true;
            slot.group_id   = group_id;
            slot.group_size = group_size;
        }
        return slot;
    }

    static void try_recover(Group &g, RecoveredPacket &out_rec) noexcept {
        if (!g.has_parity || g.recovered) return;
        if (g.data_received + 1u != g.group_size) return;

        /* Find the single missing index */
        uint8_t missing_idx = 0xFFu;
        for (uint8_t i = 0u; i < g.group_size; ++i) {
            if ((g.present_mask & (1u << i)) == 0u) {
                missing_idx = i;
                break;
            }
        }
        if (missing_idx == 0xFFu) return;

        g.recovered = true;
        const uint16_t rec_len = (g.xor_len <= kCwan2MaxPayload) ? g.xor_len : g.max_len;
        out_rec.valid    = true;
        out_rec.seq      = g.base_seq + missing_idx;
        out_rec.tier     = g.tier;
        out_rec.channels = g.channels;
        out_rec.len      = rec_len;
        if (rec_len > 0u) {
            std::memcpy(out_rec.data, g.xor_data, rec_len);
        }
    }

    Group groups_[kGroupSlots]{};
};

/* =========================================================================
 * 5. Adaptive Audio Tier Controller (ulac256 L1..L3 + PCM16 fallback)
 * ========================================================================= */
struct WanLinkMetrics {
    float    loss_pct   = 0.0f; /* 0..100 % */
    uint32_t jitter_us  = 0u;
    uint32_t rtt_us     = 0u;
};

class AdaptiveTierController {
public:
    void reset(AudioTier initial = AudioTier::kUlacL1_Lossless) noexcept {
        tier_         = initial;
        clean_streak_ = 0u;
        bad_streak_   = 0u;
    }

    AudioTier update(const WanLinkMetrics &m) noexcept {
        const bool severe   = (m.loss_pct >= 5.0f) || (m.jitter_us >= 25000u) || (m.rtt_us >= 150000u);
        const bool moderate = (m.loss_pct >= 1.5f) || (m.jitter_us >= 10000u) || (m.rtt_us >= 60000u);
        const bool clean    = (m.loss_pct <= 0.25f) && (m.jitter_us <= 4000u) && (m.rtt_us <= 35000u);

        if (severe || moderate) {
            clean_streak_ = 0u;
            ++bad_streak_;
            if (severe && bad_streak_ >= 2u) {
                if (tier_ == AudioTier::kUlacL1_Lossless)       tier_ = AudioTier::kUlacL2_Studio;
                else if (tier_ == AudioTier::kUlacL2_Studio)    tier_ = AudioTier::kUlacL3_WanCompact;
                else if (tier_ == AudioTier::kUlacL3_WanCompact) tier_ = AudioTier::kPcm16Fallback;
                bad_streak_ = 0u;
            } else if (moderate && bad_streak_ >= 3u) {
                if (tier_ == AudioTier::kUlacL1_Lossless)       tier_ = AudioTier::kUlacL2_Studio;
                else if (tier_ == AudioTier::kUlacL2_Studio)    tier_ = AudioTier::kUlacL3_WanCompact;
                bad_streak_ = 0u;
            }
        } else if (clean) {
            bad_streak_ = 0u;
            ++clean_streak_;
            if (clean_streak_ >= 6u) {
                if (tier_ == AudioTier::kPcm16Fallback)         tier_ = AudioTier::kUlacL3_WanCompact;
                else if (tier_ == AudioTier::kUlacL3_WanCompact) tier_ = AudioTier::kUlacL2_Studio;
                else if (tier_ == AudioTier::kUlacL2_Studio)    tier_ = AudioTier::kUlacL1_Lossless;
                clean_streak_ = 0u;
            }
        }
        return tier_;
    }

    AudioTier current_tier() const noexcept { return tier_; }

private:
    AudioTier tier_         = AudioTier::kUlacL1_Lossless;
    uint32_t  clean_streak_ = 0u;
    uint32_t  bad_streak_   = 0u;
};

/* =========================================================================
 * 6. Zero-Alloc Adaptive Jitter Buffer (64-slot ring)
 * ========================================================================= */
class AdaptiveJitterBuffer {
public:
    static constexpr size_t kCapacity = 64u;

    struct Frame {
        uint64_t  seq      = 0u;
        AudioTier tier     = AudioTier::kUlacL1_Lossless;
        uint8_t   channels = 2u;
        uint16_t  len      = 0u;
        uint8_t   data[kCwan2MaxPayload]{};
    };

    void reset(uint32_t min_depth_frames = 2u, uint32_t max_depth_frames = 16u) noexcept {
        for (auto &s : slots_) s.occupied = false;
        has_next_seq_    = false;
        next_play_seq_   = 0u;
        buffered_count_  = 0u;
        min_depth_       = min_depth_frames;
        max_depth_       = max_depth_frames;
        target_depth_    = min_depth_frames;
        ewma_jitter_us_  = 0u;
        last_arrival_us_ = 0u;
    }

    bool push(uint64_t seq,
              AudioTier tier,
              uint8_t channels,
              const uint8_t *payload,
              uint16_t len,
              uint64_t arrival_us) noexcept {
        if (len > kCwan2MaxPayload) return false;

        if (last_arrival_us_ > 0u && arrival_us >= last_arrival_us_) {
            const uint64_t delta = arrival_us - last_arrival_us_;
            const uint32_t dev   = (delta > 5000u) ? static_cast<uint32_t>(delta - 5000u) : static_cast<uint32_t>(5000u - delta);
            ewma_jitter_us_ = (ewma_jitter_us_ * 7u + dev) / 8u;
            const uint32_t computed = min_depth_ + (ewma_jitter_us_ / 5000u);
            target_depth_ = (computed > max_depth_) ? max_depth_ : computed;
        }
        last_arrival_us_ = arrival_us;

        if (!has_next_seq_) {
            has_next_seq_  = true;
            next_play_seq_ = seq;
        } else if (seq < next_play_seq_) {
            return false; /* Too late */
        }

        Slot &slot = slots_[seq % kCapacity];
        if (slot.occupied && slot.frame.seq == seq) {
            return true; /* Already buffered */
        }
        if (!slot.occupied) {
            ++buffered_count_;
        }
        slot.occupied       = true;
        slot.frame.seq      = seq;
        slot.frame.tier     = tier;
        slot.frame.channels = channels;
        slot.frame.len      = len;
        if (len > 0u && payload) {
            std::memcpy(slot.frame.data, payload, len);
        }
        return true;
    }

    bool pop(Frame &out_frame) noexcept {
        if (!has_next_seq_ || buffered_count_ == 0u) return false;

        /* Wait until target playout depth is reached unless next_play_seq_ is already ready and primed */
        Slot &slot = slots_[next_play_seq_ % kCapacity];
        if (slot.occupied && slot.frame.seq == next_play_seq_) {
            out_frame     = slot.frame;
            slot.occupied = false;
            --buffered_count_;
            ++next_play_seq_;
            return true;
        }

        /* Skip a gap if buffer has accumulated beyond target_depth_ */
        if (buffered_count_ >= target_depth_) {
            for (size_t step = 1u; step < kCapacity; ++step) {
                const uint64_t candidate = next_play_seq_ + step;
                Slot &s = slots_[candidate % kCapacity];
                if (s.occupied && s.frame.seq == candidate) {
                    out_frame     = s.frame;
                    s.occupied    = false;
                    --buffered_count_;
                    next_play_seq_ = candidate + 1u;
                    return true;
                }
            }
        }
        return false;
    }

    uint32_t buffered_count() const noexcept { return buffered_count_; }
    uint32_t target_depth() const noexcept { return target_depth_; }
    uint32_t ewma_jitter_us() const noexcept { return ewma_jitter_us_; }

private:
    struct Slot {
        bool  occupied = false;
        Frame frame{};
    };

    Slot     slots_[kCapacity]{};
    bool     has_next_seq_    = false;
    uint64_t next_play_seq_   = 0u;
    uint32_t buffered_count_  = 0u;
    uint32_t min_depth_       = 2u;
    uint32_t max_depth_       = 16u;
    uint32_t target_depth_    = 2u;
    uint32_t ewma_jitter_us_  = 0u;
    uint64_t last_arrival_us_ = 0u;
};

/* =========================================================================
 * 7. High-Level CWAN2 P2P Tie-Line Endpoint (rt_alloc == 0)
 * ========================================================================= */
struct Cwan2Stats {
    uint64_t tx_audio_packets  = 0u;
    uint64_t tx_fec_packets    = 0u;
    uint64_t rx_audio_packets  = 0u;
    uint64_t rx_fec_recovered  = 0u;
    uint64_t rx_auth_rejected  = 0u;
    uint64_t rx_replay_rejected = 0u;
    uint64_t rx_stun_responses = 0u;
};

class Cwan2TieLine {
public:
    void configure(const uint8_t key[kKeyBytes],
                   uint32_t tx_salt,
                   uint32_t rx_salt,
                   uint8_t fec_group_size = 4u) noexcept {
        std::memcpy(key_, key, kKeyBytes);
        tx_salt_ = tx_salt;
        rx_salt_ = rx_salt;
        tx_seq_  = 0u;
        replay_.reset();
        fec_enc_.reset(fec_group_size);
        fec_dec_.reset();
        jitter_.reset();
        tier_ctrl_.reset(AudioTier::kUlacL1_Lossless);
        stats_ = Cwan2Stats{};
        has_pending_fec_ = false;
    }

    /*
     * Encrypts and frames one audio payload into out_pkt.
     * Sets out_fec_ready = true when an XOR-FEC parity packet should be emitted via emit_fec_packet().
     */
    size_t encrypt_audio_packet(const uint8_t *payload,
                                uint16_t payload_len,
                                uint8_t channels,
                                uint8_t *out_pkt,
                                size_t out_cap,
                                bool &out_fec_ready) noexcept {
        out_fec_ready = false;
        if (!payload || payload_len > kCwan2MaxPayload - 2u ||
            out_cap < kCwan2HeaderBytes + payload_len + kTagBytes) {
            return 0u;
        }

        uint32_t group_id = 0u;
        uint8_t  group_idx = 0u;
        uint8_t  group_sz  = 0u;
        out_fec_ready = fec_enc_.push_data(payload, payload_len, group_id, group_idx, group_sz);
        has_pending_fec_ = out_fec_ready;

        Cwan2Header hdr{};
        hdr.flags           = kFlagAudio;
        hdr.tier            = tier_ctrl_.current_tier();
        hdr.channels        = channels;
        hdr.seq             = ++tx_seq_;
        hdr.fec_group_id    = group_id;
        hdr.fec_group_index = group_idx;
        hdr.fec_group_size  = group_sz;
        hdr.payload_len     = payload_len;

        const size_t total = seal_packet(hdr, payload, out_pkt);
        if (total > 0u) ++stats_.tx_audio_packets;
        return total;
    }

    /* Encrypts and frames the pending XOR-FEC parity packet */
    size_t emit_fec_packet(uint8_t channels, uint8_t *out_pkt, size_t out_cap) noexcept {
        if (!has_pending_fec_) return 0u;
        uint32_t group_id = 0u;
        const uint16_t parity_len = fec_enc_.emit_parity(scratch_buf_, sizeof(scratch_buf_), group_id);
        has_pending_fec_ = false;
        if (parity_len == 0u || out_cap < kCwan2HeaderBytes + parity_len + kTagBytes) return 0u;

        Cwan2Header hdr{};
        hdr.flags           = kFlagFecParity;
        hdr.tier            = tier_ctrl_.current_tier();
        hdr.channels        = channels;
        hdr.seq             = ++tx_seq_;
        hdr.fec_group_id    = group_id;
        hdr.fec_group_index = fec_enc_.group_size();
        hdr.fec_group_size  = fec_enc_.group_size();
        hdr.payload_len     = parity_len;

        const size_t total = seal_packet(hdr, scratch_buf_, out_pkt);
        if (total > 0u) ++stats_.tx_fec_packets;
        return total;
    }

    /*
     * Ingests a raw UDP datagram (demuxes STUN Binding Response vs CWAN2 encrypted packet).
     * Rejects tampered packets (Poly1305) and replayed packets (AntiReplayWindow) with rt_alloc == 0.
     */
    RxResult ingest_datagram(const uint8_t *pkt,
                             size_t pkt_len,
                             uint64_t arrival_us,
                             const uint8_t *expected_stun_txn = nullptr,
                             StunMappedAddress *out_stun_addr = nullptr) noexcept {
        if (!pkt || pkt_len == 0u) return RxResult::kErrMalformed;

        if (StunCodec::is_stun_packet(pkt, pkt_len)) {
            StunMappedAddress addr{};
            if (StunCodec::parse_binding_response(pkt, pkt_len, expected_stun_txn, addr)) {
                ++stats_.rx_stun_responses;
                if (out_stun_addr) *out_stun_addr = addr;
                return RxResult::kStunResponse;
            }
            return RxResult::kErrMalformed;
        }

        if (pkt_len < kCwan2HeaderBytes + kTagBytes) return RxResult::kErrMalformed;

        Cwan2Header hdr{};
        if (!Cwan2Header::deserialize(pkt, hdr)) return RxResult::kErrMalformed;
        if (pkt_len != kCwan2HeaderBytes + static_cast<size_t>(hdr.payload_len) + kTagBytes) {
            return RxResult::kErrMalformed;
        }

        /* Step 1: Anti-replay pre-check (non-mutating) */
        if (!replay_.is_acceptable(hdr.seq)) {
            ++stats_.rx_replay_rejected;
            return RxResult::kErrReplay;
        }

        /* Step 2: AEAD verify & decrypt */
        uint8_t nonce[kNonceBytes];
        derive_nonce(rx_salt_, hdr.seq, nonce);
        const uint8_t *ct  = pkt + kCwan2HeaderBytes;
        const uint8_t *tag = ct + hdr.payload_len;

        if (!chacha20_poly1305_decrypt(key_, nonce, pkt, kCwan2HeaderBytes,
                                       ct, hdr.payload_len, tag, scratch_buf_)) {
            ++stats_.rx_auth_rejected;
            return RxResult::kErrAuthFailed;
        }

        /* Step 3: Commit anti-replay ONLY after authentic Poly1305 verification */
        (void)replay_.accept(hdr.seq);

        if ((hdr.flags & kFlagKeepalive) != 0u) {
            return RxResult::kKeepalive;
        }

        XorFecDecoder::RecoveredPacket rec{};
        if ((hdr.flags & kFlagFecParity) != 0u) {
            fec_dec_.ingest_parity(hdr.fec_group_id, hdr.fec_group_size,
                                   scratch_buf_, hdr.payload_len, rec);
            if (rec.valid) {
                ++stats_.rx_fec_recovered;
                (void)jitter_.push(rec.seq, rec.tier, rec.channels, rec.data, rec.len, arrival_us);
                return RxResult::kFecRecoveredAudio;
            }
            return RxResult::kFecParityStored;
        }

        /* Normal audio packet */
        ++stats_.rx_audio_packets;
        (void)jitter_.push(hdr.seq, hdr.tier, hdr.channels, scratch_buf_, hdr.payload_len, arrival_us);
        fec_dec_.ingest_data(hdr.fec_group_id, hdr.fec_group_index, hdr.fec_group_size,
                             hdr.seq, hdr.tier, hdr.channels,
                             scratch_buf_, hdr.payload_len, rec);
        if (rec.valid) {
            ++stats_.rx_fec_recovered;
            (void)jitter_.push(rec.seq, rec.tier, rec.channels, rec.data, rec.len, arrival_us);
            return RxResult::kFecRecoveredAudio;
        }
        return RxResult::kAudioBuffered;
    }

    bool pop_audio_frame(AdaptiveJitterBuffer::Frame &out_frame) noexcept {
        return jitter_.pop(out_frame);
    }

    AudioTier update_link_metrics(const WanLinkMetrics &metrics) noexcept {
        return tier_ctrl_.update(metrics);
    }

    AudioTier current_tier() const noexcept { return tier_ctrl_.current_tier(); }
    const Cwan2Stats &stats() const noexcept { return stats_; }
    const AdaptiveJitterBuffer &jitter_buffer() const noexcept { return jitter_; }

private:
    size_t seal_packet(const Cwan2Header &hdr, const uint8_t *pt, uint8_t *out_pkt) noexcept {
        hdr.serialize(out_pkt);
        uint8_t nonce[kNonceBytes];
        derive_nonce(tx_salt_, hdr.seq, nonce);
        uint8_t *ct  = out_pkt + kCwan2HeaderBytes;
        uint8_t *tag = ct + hdr.payload_len;
        chacha20_poly1305_encrypt(key_, nonce, out_pkt, kCwan2HeaderBytes,
                                  pt, hdr.payload_len, ct, tag);
        return kCwan2HeaderBytes + static_cast<size_t>(hdr.payload_len) + kTagBytes;
    }

    uint8_t                key_[kKeyBytes]{};
    uint32_t               tx_salt_ = 0u;
    uint32_t               rx_salt_ = 0u;
    uint64_t               tx_seq_  = 0u;
    bool                   has_pending_fec_ = false;
    AntiReplayWindow       replay_{};
    XorFecEncoder          fec_enc_{4u};
    XorFecDecoder          fec_dec_{};
    AdaptiveJitterBuffer   jitter_{};
    AdaptiveTierController tier_ctrl_{};
    Cwan2Stats             stats_{};
    uint8_t                scratch_buf_[kCwan2MaxPayload]{};
};

} /* namespace lanvid::cwan2 */
