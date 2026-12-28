/*
 * CrossLink WAN Tie-Line (CWAN2) — Sovereign MIT RFC 8439 ChaCha20-Poly1305 AEAD
 * Copyright (c) 2026 CrossLink / ChronoOS Project. MIT License.
 *
 * 100% Clean-Room Sovereign C++20 implementation:
 *   - Zero external crypto libraries (0 OpenSSL, 0 libsodium)
 *   - Zero dynamic allocations (rt_alloc == 0), strictly noexcept
 *   - Constant-time Poly1305 tag verification
 *   - Portable 5x26-bit limb Poly1305 (no __int128 required on MSVC)
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lanvid::cwan2 {

inline constexpr size_t kKeyBytes   = 32u;
inline constexpr size_t kNonceBytes = 12u;
inline constexpr size_t kTagBytes   = 16u;

namespace detail {

inline uint32_t load32_le(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline void store32_le(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline void store64_le(uint8_t *p, uint64_t v) noexcept {
    store32_le(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    store32_le(p + 4, static_cast<uint32_t>((v >> 32u) & 0xFFFFFFFFull));
}

inline uint32_t rotl32(uint32_t x, unsigned n) noexcept {
    return (x << n) | (x >> (32u - n));
}

inline void chacha20_quarter_round(uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) noexcept {
    a += b; d ^= a; d = rotl32(d, 16u);
    c += d; b ^= c; b = rotl32(b, 12u);
    a += b; d ^= a; d = rotl32(d, 8u);
    c += d; b ^= c; b = rotl32(b, 7u);
}

inline void chacha20_block(const uint8_t key[32],
                           uint32_t counter,
                           const uint8_t nonce[12],
                           uint8_t out[64]) noexcept {
    static constexpr uint32_t kSigma[4] = {
        0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u
    };

    uint32_t state[16];
    state[0]  = kSigma[0];
    state[1]  = kSigma[1];
    state[2]  = kSigma[2];
    state[3]  = kSigma[3];
    for (int i = 0; i < 8; ++i) {
        state[4 + i] = load32_le(key + i * 4);
    }
    state[12] = counter;
    state[13] = load32_le(nonce + 0);
    state[14] = load32_le(nonce + 4);
    state[15] = load32_le(nonce + 8);

    uint32_t w[16];
    for (int i = 0; i < 16; ++i) w[i] = state[i];

    for (int r = 0; r < 10; ++r) {
        /* Column rounds */
        chacha20_quarter_round(w[0], w[4], w[8],  w[12]);
        chacha20_quarter_round(w[1], w[5], w[9],  w[13]);
        chacha20_quarter_round(w[2], w[6], w[10], w[14]);
        chacha20_quarter_round(w[3], w[7], w[11], w[15]);
        /* Diagonal rounds */
        chacha20_quarter_round(w[0], w[5], w[10], w[15]);
        chacha20_quarter_round(w[1], w[6], w[11], w[12]);
        chacha20_quarter_round(w[2], w[7], w[8],  w[13]);
        chacha20_quarter_round(w[3], w[4], w[9],  w[14]);
    }

    for (int i = 0; i < 16; ++i) {
        store32_le(out + i * 4, w[i] + state[i]);
    }
}

inline void chacha20_xor(const uint8_t key[32],
                         uint32_t initial_counter,
                         const uint8_t nonce[12],
                         const uint8_t *in,
                         uint8_t *out,
                         size_t len) noexcept {
    uint8_t keystream[64];
    uint32_t counter = initial_counter;
    size_t off = 0u;
    while (off < len) {
        chacha20_block(key, counter++, nonce, keystream);
        const size_t chunk = (len - off < 64u) ? (len - off) : 64u;
        for (size_t i = 0u; i < chunk; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ keystream[i]);
        }
        off += chunk;
    }
    /* Scrub stack keystream */
    volatile uint8_t *vp = keystream;
    for (size_t i = 0u; i < sizeof(keystream); ++i) vp[i] = 0u;
}

/*
 * RFC 8439 §2.5 Poly1305 using Donna-style 5 x 26-bit radix-2^26 limbs.
 * Pure standard C++20 uint32_t/uint64_t arithmetic, zero heap allocations.
 */
class Poly1305 {
public:
    explicit Poly1305(const uint8_t key32[32]) noexcept {
        init(key32);
    }

    void init(const uint8_t key32[32]) noexcept {
        /* r &= 0x0ffffffc0ffffffc0ffffffc0fffffff */
        r_[0] = (load32_le(key32 + 0)) & 0x3FFFFFFu;
        r_[1] = (load32_le(key32 + 3) >> 2u) & 0x3FFFF03u;
        r_[2] = (load32_le(key32 + 6) >> 4u) & 0x3FFC0FFu;
        r_[3] = (load32_le(key32 + 9) >> 6u) & 0x3F03FFFu;
        r_[4] = (load32_le(key32 + 12) >> 8u) & 0x00FFFFFu;

        h_[0] = h_[1] = h_[2] = h_[3] = h_[4] = 0u;

        pad_[0] = load32_le(key32 + 16);
        pad_[1] = load32_le(key32 + 20);
        pad_[2] = load32_le(key32 + 24);
        pad_[3] = load32_le(key32 + 28);

        leftover_ = 0u;
    }

    void update(const uint8_t *m, size_t bytes) noexcept {
        if (bytes == 0u || !m) return;

        if (leftover_ > 0u) {
            size_t want = 16u - leftover_;
            if (want > bytes) want = bytes;
            for (size_t i = 0u; i < want; ++i) {
                buf_[leftover_ + i] = m[i];
            }
            bytes -= want;
            m += want;
            leftover_ += want;
            if (leftover_ < 16u) return;
            process_blocks(buf_, 16u, false);
            leftover_ = 0u;
        }

        if (bytes >= 16u) {
            const size_t want = bytes & ~size_t(15u);
            process_blocks(m, want, false);
            m += want;
            bytes -= want;
        }

        if (bytes > 0u) {
            for (size_t i = 0u; i < bytes; ++i) {
                buf_[i] = m[i];
            }
            leftover_ = bytes;
        }
    }

    void pad16_zero() noexcept {
        if (leftover_ > 0u) {
            static constexpr uint8_t kZeros[16]{};
            update(kZeros, 16u - leftover_);
        }
    }

    void finish(uint8_t mac[16]) noexcept {
        if (leftover_ > 0u) {
            buf_[leftover_] = 1u;
            for (size_t i = leftover_ + 1u; i < 16u; ++i) {
                buf_[i] = 0u;
            }
            process_blocks(buf_, 16u, true);
            leftover_ = 0u;
        }

        /* Full carry chain */
        uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];
        uint32_t c;
        c = h1 >> 26u; h1 &= 0x3FFFFFFu;
        h2 += c; c = h2 >> 26u; h2 &= 0x3FFFFFFu;
        h3 += c; c = h3 >> 26u; h3 &= 0x3FFFFFFu;
        h4 += c; c = h4 >> 26u; h4 &= 0x3FFFFFFu;
        h0 += c * 5u; c = h0 >> 26u; h0 &= 0x3FFFFFFu;
        h1 += c;

        /* Compute h + -p = h + 5 - 2^130 */
        uint32_t g0 = h0 + 5u; c = g0 >> 26u; g0 &= 0x3FFFFFFu;
        uint32_t g1 = h1 + c;  c = g1 >> 26u; g1 &= 0x3FFFFFFu;
        uint32_t g2 = h2 + c;  c = g2 >> 26u; g2 &= 0x3FFFFFFu;
        uint32_t g3 = h3 + c;  c = g3 >> 26u; g3 &= 0x3FFFFFFu;
        uint32_t g4 = h4 + c - (1u << 26u);

        /* Select h if h < p, or g if h >= p */
        uint32_t mask = (g4 >> 31u) - 1u;
        g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
        mask = ~mask;
        h0 = (h0 & mask) | g0;
        h1 = (h1 & mask) | g1;
        h2 = (h2 & mask) | g2;
        h3 = (h3 & mask) | g3;
        h4 = (h4 & mask) | g4;

        /* h = h % (2^128) */
        uint32_t f0 = ((h0)       | (h1 << 26u));
        uint32_t f1 = ((h1 >> 6u) | (h2 << 20u));
        uint32_t f2 = ((h2 >> 12u)| (h3 << 14u));
        uint32_t f3 = ((h3 >> 18u)| (h4 << 8u));

        /* mac = (h + pad) % (2^128) */
        uint64_t f;
        f = static_cast<uint64_t>(f0) + pad_[0];                f0 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f1) + pad_[1] + (f >> 32u);   f1 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f2) + pad_[2] + (f >> 32u);   f2 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f3) + pad_[3] + (f >> 32u);   f3 = static_cast<uint32_t>(f);

        store32_le(mac + 0,  f0);
        store32_le(mac + 4,  f1);
        store32_le(mac + 8,  f2);
        store32_le(mac + 12, f3);
    }

private:
    void process_blocks(const uint8_t *m, size_t bytes, bool is_final_partial) noexcept {
        const uint32_t hibit = is_final_partial ? 0u : (1u << 24u);

        const uint32_t r0 = r_[0], r1 = r_[1], r2 = r_[2], r3 = r_[3], r4 = r_[4];
        const uint32_t s1 = r1 * 5u;
        const uint32_t s2 = r2 * 5u;
        const uint32_t s3 = r3 * 5u;
        const uint32_t s4 = r4 * 5u;

        uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];

        while (bytes >= 16u) {
            /* h += m[i] */
            h0 += (load32_le(m + 0)) & 0x3FFFFFFu;
            h1 += (load32_le(m + 3) >> 2u) & 0x3FFFFFFu;
            h2 += (load32_le(m + 6) >> 4u) & 0x3FFFFFFu;
            h3 += (load32_le(m + 9) >> 6u) & 0x3FFFFFFu;
            h4 += (load32_le(m + 12) >> 8u) | hibit;

            /* h *= r */
            uint64_t d0 = static_cast<uint64_t>(h0) * r0 +
                          static_cast<uint64_t>(h1) * s4 +
                          static_cast<uint64_t>(h2) * s3 +
                          static_cast<uint64_t>(h3) * s2 +
                          static_cast<uint64_t>(h4) * s1;
            uint64_t d1 = static_cast<uint64_t>(h0) * r1 +
                          static_cast<uint64_t>(h1) * r0 +
                          static_cast<uint64_t>(h2) * s4 +
                          static_cast<uint64_t>(h3) * s3 +
                          static_cast<uint64_t>(h4) * s2;
            uint64_t d2 = static_cast<uint64_t>(h0) * r2 +
                          static_cast<uint64_t>(h1) * r1 +
                          static_cast<uint64_t>(h2) * r0 +
                          static_cast<uint64_t>(h3) * s4 +
                          static_cast<uint64_t>(h4) * s3;
            uint64_t d3 = static_cast<uint64_t>(h0) * r3 +
                          static_cast<uint64_t>(h1) * r2 +
                          static_cast<uint64_t>(h2) * r1 +
                          static_cast<uint64_t>(h3) * r0 +
                          static_cast<uint64_t>(h4) * s4;
            uint64_t d4 = static_cast<uint64_t>(h0) * r4 +
                          static_cast<uint64_t>(h1) * r3 +
                          static_cast<uint64_t>(h2) * r2 +
                          static_cast<uint64_t>(h3) * r1 +
                          static_cast<uint64_t>(h4) * r0;

            /* Partial reduction mod 2^130 - 5 */
            uint32_t c;
            c = static_cast<uint32_t>(d0 >> 26u); h0 = static_cast<uint32_t>(d0) & 0x3FFFFFFu;
            d1 += c; c = static_cast<uint32_t>(d1 >> 26u); h1 = static_cast<uint32_t>(d1) & 0x3FFFFFFu;
            d2 += c; c = static_cast<uint32_t>(d2 >> 26u); h2 = static_cast<uint32_t>(d2) & 0x3FFFFFFu;
            d3 += c; c = static_cast<uint32_t>(d3 >> 26u); h3 = static_cast<uint32_t>(d3) & 0x3FFFFFFu;
            d4 += c; c = static_cast<uint32_t>(d4 >> 26u); h4 = static_cast<uint32_t>(d4) & 0x3FFFFFFu;
            h0 += c * 5u; c = h0 >> 26u; h0 &= 0x3FFFFFFu;
            h1 += c;

            m += 16u;
            bytes -= 16u;
        }

        h_[0] = h0; h_[1] = h1; h_[2] = h2; h_[3] = h3; h_[4] = h4;
    }

    uint32_t r_[5]{};
    uint32_t h_[5]{};
    uint32_t pad_[4]{};
    uint8_t  buf_[16]{};
    size_t   leftover_ = 0u;
};

} /* namespace detail */

/* Constant-time 16-byte tag comparison */
inline bool ct_tag_eq(const uint8_t a[kTagBytes], const uint8_t b[kTagBytes]) noexcept {
    uint8_t diff = 0u;
    for (size_t i = 0u; i < kTagBytes; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

/*
 * RFC 8439 §2.8 AEAD_CHACHA20_POLY1305 Encrypt (in-place safe: ciphertext may alias plaintext).
 * Zero dynamic allocations (rt_alloc == 0).
 */
inline void chacha20_poly1305_encrypt(const uint8_t key[kKeyBytes],
                                      const uint8_t nonce[kNonceBytes],
                                      const uint8_t *aad,
                                      size_t aad_len,
                                      const uint8_t *plaintext,
                                      size_t len,
                                      uint8_t *ciphertext,
                                      uint8_t out_tag[kTagBytes]) noexcept {
    /* Step 1: Poly1305 one-time key = first 32 bytes of ChaCha20(key, counter=0, nonce) */
    uint8_t otk_block[64];
    detail::chacha20_block(key, 0u, nonce, otk_block);

    /* Step 2: Encrypt plaintext with ChaCha20(key, counter=1, nonce) */
    if (len > 0u) {
        detail::chacha20_xor(key, 1u, nonce, plaintext, ciphertext, len);
    }

    /* Step 3: Poly1305 MAC over AAD || pad16 || ciphertext || pad16 || len64(AAD) || len64(ct) */
    detail::Poly1305 poly(otk_block);
    if (aad_len > 0u) {
        poly.update(aad, aad_len);
        poly.pad16_zero();
    }
    if (len > 0u) {
        poly.update(ciphertext, len);
        poly.pad16_zero();
    }
    uint8_t lens[16];
    detail::store64_le(lens + 0, static_cast<uint64_t>(aad_len));
    detail::store64_le(lens + 8, static_cast<uint64_t>(len));
    poly.update(lens, 16u);
    poly.finish(out_tag);

    /* Scrub one-time key block */
    volatile uint8_t *vp = otk_block;
    for (size_t i = 0u; i < sizeof(otk_block); ++i) vp[i] = 0u;
}

/*
 * RFC 8439 §2.8 AEAD_CHACHA20_POLY1305 Decrypt & Verify.
 * Verifies tag in constant time BEFORE decrypting (fail-closed, zero plaintext leak on tamper).
 * Zero dynamic allocations (rt_alloc == 0).
 */
inline bool chacha20_poly1305_decrypt(const uint8_t key[kKeyBytes],
                                      const uint8_t nonce[kNonceBytes],
                                      const uint8_t *aad,
                                      size_t aad_len,
                                      const uint8_t *ciphertext,
                                      size_t len,
                                      const uint8_t tag[kTagBytes],
                                      uint8_t *plaintext) noexcept {
    uint8_t otk_block[64];
    detail::chacha20_block(key, 0u, nonce, otk_block);

    detail::Poly1305 poly(otk_block);
    if (aad_len > 0u) {
        poly.update(aad, aad_len);
        poly.pad16_zero();
    }
    if (len > 0u) {
        poly.update(ciphertext, len);
        poly.pad16_zero();
    }
    uint8_t lens[16];
    detail::store64_le(lens + 0, static_cast<uint64_t>(aad_len));
    detail::store64_le(lens + 8, static_cast<uint64_t>(len));
    poly.update(lens, 16u);

    uint8_t expected_tag[kTagBytes];
    poly.finish(expected_tag);

    volatile uint8_t *vp = otk_block;
    for (size_t i = 0u; i < sizeof(otk_block); ++i) vp[i] = 0u;

    if (!ct_tag_eq(expected_tag, tag)) {
        return false;
    }

    if (len > 0u) {
        detail::chacha20_xor(key, 1u, nonce, ciphertext, plaintext, len);
    }
    return true;
}

/*
 * Built-in RFC 8439 §2.8.2 Test Vector Self-Test (rt_alloc == 0).
 */
inline bool rfc8439_selftest() noexcept {
    static constexpr uint8_t kKey[32] = {
        0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
        0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
        0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
        0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f
    };
    static constexpr uint8_t kNonce[12] = {
        0x07, 0x00, 0x00, 0x00, 0x40, 0x41, 0x42, 0x43,
        0x44, 0x45, 0x46, 0x47
    };
    static constexpr uint8_t kAad[12] = {
        0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3,
        0xc4, 0xc5, 0xc6, 0xc7
    };
    static constexpr char kPt[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one "
        "tip for the future, sunscreen would be it.";
    static constexpr size_t kPtLen = sizeof(kPt) - 1u; /* 114 bytes */

    static constexpr uint8_t kExpectedCt[114] = {
        0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e, 0xc2,
        0xa4, 0xad, 0xed, 0x51, 0x29, 0x6e, 0x08, 0xfe, 0xa9, 0xe2, 0xb5, 0xa7, 0x36, 0xee, 0x62, 0xd6,
        0x3d, 0xbe, 0xa4, 0x5e, 0x8c, 0xa9, 0x67, 0x12, 0x82, 0xfa, 0xfb, 0x69, 0xda, 0x92, 0x72, 0x8b,
        0x1a, 0x71, 0xde, 0x0a, 0x9e, 0x06, 0x0b, 0x29, 0x05, 0xd6, 0xa5, 0xb6, 0x7e, 0xcd, 0x3b, 0x36,
        0x92, 0xdd, 0xbd, 0x7f, 0x2d, 0x77, 0x8b, 0x8c, 0x98, 0x03, 0xae, 0xe3, 0x28, 0x09, 0x1b, 0x58,
        0xfa, 0xb3, 0x24, 0xe4, 0xfa, 0xd6, 0x75, 0x94, 0x55, 0x85, 0x80, 0x8b, 0x48, 0x31, 0xd7, 0xbc,
        0x3f, 0xf4, 0xde, 0xf0, 0x8e, 0x4b, 0x7a, 0x9d, 0xe5, 0x76, 0xd2, 0x65, 0x86, 0xce, 0xc6, 0x4b,
        0x61, 0x16
    };
    static constexpr uint8_t kExpectedTag[16] = {
        0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a,
        0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91
    };

    uint8_t ct[kPtLen]{};
    uint8_t tag[kTagBytes]{};
    chacha20_poly1305_encrypt(kKey, kNonce, kAad, sizeof(kAad),
                              reinterpret_cast<const uint8_t *>(kPt), kPtLen,
                              ct, tag);
    if (std::memcmp(ct, kExpectedCt, kPtLen) != 0) return false;
    if (!ct_tag_eq(tag, kExpectedTag)) return false;

    uint8_t pt_out[kPtLen]{};
    if (!chacha20_poly1305_decrypt(kKey, kNonce, kAad, sizeof(kAad),
                                   ct, kPtLen, tag, pt_out)) {
        return false;
    }
    return std::memcmp(pt_out, kPt, kPtLen) == 0;
}

} /* namespace lanvid::cwan2 */
