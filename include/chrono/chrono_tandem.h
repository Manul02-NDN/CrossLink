/*
 * ChronoOS Tandem Hub, CLNK v2 Session/Discovery, CSPL2 256-ch HMAC Manifest & ULAC-IEM Contract (v1.4.0-unified)
 * Clean-Room C++20 / C99 header shared between Xeon (Linux musl) and Windows/macOS Studio Clients.
 */
#ifndef CHRONO_TANDEM_H
#define CHRONO_TANDEM_H

#include <stddef.h>
#include <stdint.h>

#define CHRONO_PORT_SPLIT_TX_A    50210U
#define CHRONO_PORT_MANIFEST      50211U
#define CHRONO_PORT_ULAC_IEM      50212U
#define CHRONO_PORT_RETURN_RX_A   50214U
#define CHRONO_PORT_LAN_MIDI      50215U
#define CHRONO_PORT_SPLIT_TX_B    50216U
#define CHRONO_PORT_RETURN_RX_B   50218U
#define CHRONO_PORT_CLNK_DISC     50300U
#define CHRONO_PORT_LVSP_DISC     5028U

#define CHRONO_MATRIX_DIM         512U
#define CHRONO_MAX_SPARSE_ROUTES  4096U
#define CHRONO_MAX_SCENES         64U
#define CHRONO_SHOW_MAGIC         0x4348534857303430ULL
#define CHRONO_TANDEM_KEY_BYTES   32U
#define CHRONO_HMAC64_BYTES       8U

#define CHRONO_IEM_MAGIC_0 'C'
#define CHRONO_IEM_MAGIC_1 'I'
#define CHRONO_IEM_MAGIC_2 'E'
#define CHRONO_IEM_MAGIC_3 'M'
#define CHRONO_IEM_FLAG_TWIN_TAIL 0x01U

#define CHRONO_CSPL2_VERSION          2U
#define CHRONO_CSPL2_TYPE_MANIFEST    1U
#define CHRONO_CSPL2_TYPE_CONTROL_CMD 2U
#define CHRONO_CSPL2_FLAG_HMAC64      0x01U
#define CHRONO_CSPL2_FLAG_STUDIO_PTT  0x02U
#define CHRONO_CSPL2_FLAG_STAGE_PTT   0x04U
#define CHRONO_CSPL2_FLAG_CUE_DIM     0x08U
#define CHRONO_CSPL2_FLAG_ON_AIR      0x10U

#define CHRONO_CSPL2_CMD_SET_PREAMP   1U
#define CHRONO_CSPL2_CMD_SET_TIELINE  2U
#define CHRONO_CSPL2_CMD_PING_SUB     3U
#define CHRONO_CSPL2_CMD_SET_TAP      4U

#ifdef __cplusplus
#include <cstring>

namespace chrono::tandem {

inline void store_le16(uint8_t *p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
}
inline void store_le32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}
inline void store_le64(uint8_t *p, uint64_t v) noexcept {
    store_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    store_le32(p + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}
inline uint16_t load_le16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t load_le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t load_le64(const uint8_t *p) noexcept {
    return static_cast<uint64_t>(load_le32(p)) | (static_cast<uint64_t>(load_le32(p + 4)) << 32);
}

namespace detail {
inline uint32_t rotr32(uint32_t x, uint32_t n) noexcept { return (x >> n) | (x << (32U - n)); }

inline void sha256_compress(uint32_t st[8], const uint8_t blk[64]) noexcept {
    static constexpr uint32_t K[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
               (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(blk[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7U) ^ rotr32(w[i - 15], 18U) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17U) ^ rotr32(w[i - 2], 19U) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + K[i] + w[i];
        const uint32_t S0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        const uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

struct Sha256Mini {
    uint32_t st[8] = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
    };
    uint8_t  buf[64]{};
    uint64_t total = 0;

    void update(const uint8_t *p, size_t n) noexcept {
        size_t fill = static_cast<size_t>(total & 63ULL);
        total += n;
        if (fill > 0U && fill + n >= 64U) {
            const size_t take = 64U - fill;
            std::memcpy(buf + fill, p, take);
            sha256_compress(st, buf);
            p += take;
            n -= take;
            fill = 0U;
        }
        while (n >= 64U) {
            sha256_compress(st, p);
            p += 64U;
            n -= 64U;
        }
        if (n > 0U) std::memcpy(buf + fill, p, n);
    }

    void finish(uint8_t out[32]) noexcept {
        const uint64_t bits = total * 8ULL;
        size_t fill = static_cast<size_t>(total & 63ULL);
        buf[fill++] = 0x80U;
        if (fill > 56U) {
            std::memset(buf + fill, 0, 64U - fill);
            sha256_compress(st, buf);
            fill = 0U;
        }
        std::memset(buf + fill, 0, 56U - fill);
        for (int i = 0; i < 8; ++i) buf[56 + i] = static_cast<uint8_t>((bits >> ((7 - i) * 8)) & 0xFFU);
        sha256_compress(st, buf);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((st[i] >> 24) & 0xFFU);
            out[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 16) & 0xFFU);
            out[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 8) & 0xFFU);
            out[i * 4 + 3] = static_cast<uint8_t>(st[i] & 0xFFU);
        }
    }
};
} /* namespace detail */

inline void hmac_sha256_64(const uint8_t key32[CHRONO_TANDEM_KEY_BYTES],
                           const uint8_t *msg, size_t msg_len,
                           uint8_t out_tag8[CHRONO_HMAC64_BYTES]) noexcept {
    uint8_t k_ipad[64]{}, k_opad[64]{};
    for (size_t i = 0; i < 64U; ++i) {
        const uint8_t kb = (i < CHRONO_TANDEM_KEY_BYTES) ? key32[i] : 0U;
        k_ipad[i] = static_cast<uint8_t>(kb ^ 0x36U);
        k_opad[i] = static_cast<uint8_t>(kb ^ 0x5CU);
    }
    uint8_t inner[32];
    detail::Sha256Mini h1;
    h1.update(k_ipad, 64U);
    if (msg_len > 0U) h1.update(msg, msg_len);
    h1.finish(inner);

    uint8_t full[32];
    detail::Sha256Mini h2;
    h2.update(k_opad, 64U);
    h2.update(inner, 32U);
    h2.finish(full);
    std::memcpy(out_tag8, full, CHRONO_HMAC64_BYTES);
}

inline bool ct_tag8_eq(const uint8_t a[8], const uint8_t b[8]) noexcept {
    uint8_t diff = 0U;
    for (size_t i = 0; i < 8U; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0U;
}

class AntiReplayWindow64 {
public:
    void reset() noexcept {
        initialized_ = false;
        max_nonce_   = 0ULL;
        bitmap_      = 0ULL;
    }

    bool accept(uint64_t nonce) noexcept {
        if (nonce == 0ULL) return false;
        if (!initialized_) {
            initialized_ = true;
            max_nonce_   = nonce;
            bitmap_      = 1ULL;
            return true;
        }
        if (nonce > max_nonce_) {
            const uint64_t shift = nonce - max_nonce_;
            bitmap_ = (shift >= 64ULL) ? 1ULL : ((bitmap_ << shift) | 1ULL);
            max_nonce_ = nonce;
            return true;
        }
        const uint64_t age = max_nonce_ - nonce;
        if (age >= 64ULL) return false;
        const uint64_t bit = 1ULL << age;
        if ((bitmap_ & bit) != 0ULL) return false;
        bitmap_ |= bit;
        return true;
    }

private:
    bool     initialized_ = false;
    uint64_t max_nonce_   = 0ULL;
    uint64_t bitmap_      = 0ULL;
};

#pragma pack(push, 1)
struct Cspl2ManifestPacket {
    uint8_t  magic[4];
    uint8_t  version;
    uint8_t  pkt_type;
    uint8_t  flags;
    uint8_t  active_scene_id;
    uint64_t seq_nonce;
    uint64_t split_rev_64;
    int16_t  cue_dim_db_x10;
    uint16_t active_channels;
    uint32_t sample_rate;
    uint64_t phantom_48v[4];
    uint64_t pad_on[4];
    uint64_t phase_inv[4];
    uint64_t tap_post_clean[4];
    uint64_t stage_muted[4];
    uint64_t hot_spare_b[4];
    uint64_t clip_alert[4];
    uint64_t recall_safe[4];
    int16_t  analog_gain_db_x10[256];
    int16_t  studio_trim_comp_db_x10[256];
    uint8_t  name_chunk_base;
    uint8_t  name_chunk_count;
    uint16_t clip_alert_count;
    uint16_t ch0_fb_notch_hz;
    uint16_t reserved_hdr;
    char     ch_names[2][16];
    uint8_t  hmac64[8];
};
static_assert(sizeof(Cspl2ManifestPacket) == 1360, "Cspl2ManifestPacket must be 1360 bytes");

struct Cspl2ControlPacket {
    uint8_t  magic[4];
    uint8_t  version;
    uint8_t  pkt_type;
    uint8_t  cmd_op;
    uint8_t  flags;
    uint64_t seq_nonce;
    uint16_t channel;
    int16_t  param_i16;
    uint32_t param_u32;
    uint8_t  hmac64[8];
};
static_assert(sizeof(Cspl2ControlPacket) == 32, "Cspl2ControlPacket must be 32 bytes");

struct Ciem2SubPacket {
    uint8_t  magic[4];
    uint8_t  version;
    uint8_t  op;
    uint8_t  aux_bus;
    uint8_t  frame_samples;
    uint8_t  profile;
    uint8_t  flags;
    uint8_t  reserved[6];
    uint64_t seq_nonce;
    uint8_t  hmac64[8];
};
static_assert(sizeof(Ciem2SubPacket) == 32, "Ciem2SubPacket must be 32 bytes");

struct IemPacketHeader {
    uint8_t  magic[4];
    uint8_t  aux_bus;
    uint8_t  frame_samples;
    uint8_t  profile;
    uint8_t  flags;
    uint32_t seq;
    uint16_t cur_len;
    uint16_t prev_len;
};
static_assert(sizeof(IemPacketHeader) == 16, "IemPacketHeader must be 16 bytes");
#pragma pack(pop)

inline void sign_cspl2_manifest(Cspl2ManifestPacket &pkt, const uint8_t key32[CHRONO_TANDEM_KEY_BYTES]) noexcept {
    pkt.magic[0] = 'C'; pkt.magic[1] = 'S'; pkt.magic[2] = 'P'; pkt.magic[3] = 'L';
    pkt.version  = CHRONO_CSPL2_VERSION;
    pkt.pkt_type = CHRONO_CSPL2_TYPE_MANIFEST;
    pkt.flags   |= CHRONO_CSPL2_FLAG_HMAC64;
    hmac_sha256_64(key32, reinterpret_cast<const uint8_t *>(&pkt),
                   sizeof(Cspl2ManifestPacket) - CHRONO_HMAC64_BYTES, pkt.hmac64);
}

inline bool verify_cspl2_manifest(const uint8_t *buf, size_t len,
                                  const uint8_t key32[CHRONO_TANDEM_KEY_BYTES],
                                  bool require_hmac,
                                  AntiReplayWindow64 *replay,
                                  Cspl2ManifestPacket &out) noexcept {
    if (len != sizeof(Cspl2ManifestPacket)) return false;
    if (buf[0] != 'C' || buf[1] != 'S' || buf[2] != 'P' || buf[3] != 'L' ||
        buf[4] != CHRONO_CSPL2_VERSION || buf[5] != CHRONO_CSPL2_TYPE_MANIFEST) {
        return false;
    }
    std::memcpy(&out, buf, sizeof(Cspl2ManifestPacket));
    const bool has_hmac = (out.flags & CHRONO_CSPL2_FLAG_HMAC64) != 0U;
    if (require_hmac && !has_hmac) return false;
    if (has_hmac && key32 != nullptr) {
        uint8_t exp[8];
        hmac_sha256_64(key32, buf, sizeof(Cspl2ManifestPacket) - CHRONO_HMAC64_BYTES, exp);
        if (!ct_tag8_eq(exp, out.hmac64)) return false;
    }
    if (replay != nullptr && !replay->accept(out.seq_nonce)) return false;
    return true;
}

inline void sign_cspl2_control(Cspl2ControlPacket &pkt, const uint8_t key32[CHRONO_TANDEM_KEY_BYTES]) noexcept {
    pkt.magic[0] = 'C'; pkt.magic[1] = 'S'; pkt.magic[2] = 'P'; pkt.magic[3] = 'L';
    pkt.version  = CHRONO_CSPL2_VERSION;
    pkt.pkt_type = CHRONO_CSPL2_TYPE_CONTROL_CMD;
    pkt.flags   |= CHRONO_CSPL2_FLAG_HMAC64;
    hmac_sha256_64(key32, reinterpret_cast<const uint8_t *>(&pkt),
                   sizeof(Cspl2ControlPacket) - CHRONO_HMAC64_BYTES, pkt.hmac64);
}

inline void sign_ciem2_sub(Ciem2SubPacket &pkt, const uint8_t key32[CHRONO_TANDEM_KEY_BYTES]) noexcept {
    pkt.magic[0] = 'C'; pkt.magic[1] = 'I'; pkt.magic[2] = 'E'; pkt.magic[3] = 'M';
    pkt.version  = 2U;
    pkt.flags   |= 0x01U;
    hmac_sha256_64(key32, reinterpret_cast<const uint8_t *>(&pkt),
                   sizeof(Ciem2SubPacket) - CHRONO_HMAC64_BYTES, pkt.hmac64);
}

inline void derive_default_tandem_key(uint8_t out_key32[CHRONO_TANDEM_KEY_BYTES]) noexcept {
    const char *dom  = "CHRONO_TANDEM_CSPL2_KEY|";
    const char *seed = "CHRONO_TANDEM_DEFAULT_BOOTSTRAP_SEED_V140";
    detail::Sha256Mini h;
    h.update(reinterpret_cast<const uint8_t *>(dom), std::strlen(dom));
    h.update(reinterpret_cast<const uint8_t *>(seed), std::strlen(seed));
    h.finish(out_key32);
}

inline bool parse_key_hex32(const char *hex, uint8_t out_key32[CHRONO_TANDEM_KEY_BYTES]) noexcept {
    if (hex == nullptr) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < CHRONO_TANDEM_KEY_BYTES; ++i) {
        if (hex[i * 2] == '\0' || hex[i * 2 + 1] == '\0') return false;
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out_key32[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

} /* namespace chrono::tandem */
#endif /* __cplusplus */

#endif /* CHRONO_TANDEM_H */
