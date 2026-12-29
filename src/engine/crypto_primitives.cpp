/*
 * ChronoOS Clean-Room Sovereign Cryptographic Primitives
 * Copyright (c) 2026 ChronoOS Project. C++20 Clean-Room Implementation (0 GPL/LGPL).
 */

#include "crypto_primitives.hpp"
#include <lanvid/fs_utf8.hpp>

#include <cstdio>
#include <cstring>

namespace chrono::crypto {

bool ct_memeq(const void *a, const void *b, size_t len) noexcept {
    const auto *pa = static_cast<const volatile uint8_t *>(a);
    const auto *pb = static_cast<const volatile uint8_t *>(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(pa[i] ^ pb[i]);
    }
    return diff == 0;
}

std::string to_hex(const uint8_t *data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[2 * i]     = kHex[(data[i] >> 4) & 0x0F];
        out[2 * i + 1] = kHex[data[i] & 0x0F];
    }
    return out;
}

static int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool from_hex(std::string_view hex, uint8_t *out, size_t expected_len) noexcept {
    if (hex.size() != expected_len * 2) return false;
    for (size_t i = 0; i < expected_len; ++i) {
        int hi = hex_nibble(hex[2 * i]);
        int lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string base64_encode(const uint8_t *data, size_t len) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

std::string base64url_encode(const uint8_t *data, size_t len) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kTbl[(v >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kTbl[v & 0x3F]);
    }
    return out;
}

bool base64url_decode(std::string_view in, std::vector<uint8_t> &out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : in) {
        if (ch == '=') break;
        int val = -1;
        if (ch >= 'A' && ch <= 'Z') val = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') val = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') val = ch - '0' + 52;
        else if (ch == '-' || ch == '+') val = 62;
        else if (ch == '_' || ch == '/') val = 63;
        else return false;

        acc = (acc << 6) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return true;
}

/* ============================ SHA-1 (RFC 6455) ============================ */
static inline uint32_t rol32(uint32_t x, unsigned n) noexcept {
    return (x << n) | (x >> (32U - n));
}

static inline uint32_t ror32(uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32U - n));
}

static inline uint64_t ror64(uint64_t x, unsigned n) noexcept {
    return (x >> n) | (x << (64U - n));
}

static inline uint32_t load_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

static inline void store_be32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

static inline uint64_t load_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(load_be32(p)) << 32) |
           static_cast<uint64_t>(load_be32(p + 4));
}

static inline void store_be64(uint8_t *p, uint64_t v) noexcept {
    store_be32(p, static_cast<uint32_t>(v >> 32));
    store_be32(p + 4, static_cast<uint32_t>(v));
}

static void sha1_block(uint32_t h[5], const uint8_t blk[64]) noexcept {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(blk + i * 4);
    for (int i = 16; i < 80; ++i) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f = 0, k = 0;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999U; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1U; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6U; }
        uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = tmp;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

std::array<uint8_t, 20> sha1(const void *data, size_t len) noexcept {
    uint32_t h[5] = {0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
    const auto *p = static_cast<const uint8_t *>(data);
    size_t rem = len;
    while (rem >= 64) {
        sha1_block(h, p);
        p += 64;
        rem -= 64;
    }
    uint8_t pad[128] = {};
    if (rem > 0) std::memcpy(pad, p, rem);
    pad[rem] = 0x80;
    size_t pad_len = (rem < 56) ? 64 : 128;
    store_be64(pad + pad_len - 8, static_cast<uint64_t>(len) * 8ULL);
    sha1_block(h, pad);
    if (pad_len == 128) sha1_block(h, pad + 64);

    std::array<uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i) store_be32(out.data() + i * 4, h[i]);
    return out;
}

std::string websocket_accept_key(std::string_view client_key) {
    std::string concat(client_key);
    concat.append("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    auto digest = sha1(concat.data(), concat.size());
    return base64_encode(digest.data(), digest.size());
}

/* ================================ SHA-256 ================================ */
static constexpr uint32_t kSha256K[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

Sha256::Sha256() noexcept { reset(); }

void Sha256::reset() noexcept {
    state_[0] = 0x6a09e667U; state_[1] = 0xbb67ae85U;
    state_[2] = 0x3c6ef372U; state_[3] = 0xa54ff53aU;
    state_[4] = 0x510e527fU; state_[5] = 0x9b05688cU;
    state_[6] = 0x1f83d9abU; state_[7] = 0x5be0cd19U;
    total_bytes_ = 0;
    buf_len_ = 0;
}

void Sha256::transform(const uint8_t block[64]) noexcept {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
}

void Sha256::update(const void *data, size_t len) noexcept {
    const auto *p = static_cast<const uint8_t *>(data);
    total_bytes_ += len;
    if (buf_len_ > 0) {
        size_t take = 64 - buf_len_;
        if (take > len) take = len;
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        len -= take;
        if (buf_len_ == 64) {
            transform(buf_);
            buf_len_ = 0;
        }
    }
    while (len >= 64) {
        transform(p);
        p += 64;
        len -= 64;
    }
    if (len > 0) {
        std::memcpy(buf_, p, len);
        buf_len_ = len;
    }
}

std::array<uint8_t, 32> Sha256::finalize() noexcept {
    uint8_t pad[128] = {};
    if (buf_len_ > 0) std::memcpy(pad, buf_, buf_len_);
    pad[buf_len_] = 0x80;
    size_t pad_len = (buf_len_ < 56) ? 64 : 128;
    store_be64(pad + pad_len - 8, total_bytes_ * 8ULL);
    transform(pad);
    if (pad_len == 128) transform(pad + 64);

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) store_be32(out.data() + i * 4, state_[i]);
    return out;
}

std::array<uint8_t, 32> sha256(const void *data, size_t len) noexcept {
    Sha256 ctx;
    ctx.update(data, len);
    return ctx.finalize();
}

std::string sha256_hex(const void *data, size_t len) {
    auto d = sha256(data, len);
    return to_hex(d.data(), d.size());
}

bool sha256_file(const char *path, std::array<uint8_t, 32> &out_digest) noexcept {
    FILE *f = path ? lanvid::fs::wfopen_utf8(path, "rb") : nullptr;
    if (!f) return false;
    Sha256 ctx;
    uint8_t buf[65536];
    for (;;) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) ctx.update(buf, n);
        if (n < sizeof(buf)) {
            if (std::ferror(f)) {
                std::fclose(f);
                return false;
            }
            break;
        }
    }
    std::fclose(f);
    out_digest = ctx.finalize();
    return true;
}

std::array<uint8_t, 32> hmac_sha256(const void *key, size_t key_len,
                                    const void *data, size_t data_len) noexcept {
    uint8_t k_block[64] = {};
    if (key_len > 64) {
        auto kh = sha256(key, key_len);
        std::memcpy(k_block, kh.data(), 32);
    } else if (key_len > 0) {
        std::memcpy(k_block, key, key_len);
    }

    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = static_cast<uint8_t>(k_block[i] ^ 0x36U);
        opad[i] = static_cast<uint8_t>(k_block[i] ^ 0x5CU);
    }

    Sha256 inner;
    inner.update(ipad, 64);
    if (data_len > 0) inner.update(data, data_len);
    auto inner_digest = inner.finalize();

    Sha256 outer;
    outer.update(opad, 64);
    outer.update(inner_digest.data(), 32);
    return outer.finalize();
}

/* ================================ SHA-512 ================================ */
static constexpr uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
};

Sha512::Sha512() noexcept { reset(); }

void Sha512::reset() noexcept {
    state_[0] = 0x6a09e667f3bcc908ULL; state_[1] = 0xbb67ae8584caa73bULL;
    state_[2] = 0x3c6ef372fe94f82bULL; state_[3] = 0xa54ff53a5f1d36f1ULL;
    state_[4] = 0x510e527fade682d1ULL; state_[5] = 0x9b05688c2b3e6c1fULL;
    state_[6] = 0x1f83d9abfb41bd6bULL; state_[7] = 0x5be0cd19137e2179ULL;
    total_low_ = 0;
    total_high_ = 0;
    buf_len_ = 0;
}

void Sha512::transform(const uint8_t block[128]) noexcept {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = load_be64(block + i * 8);
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint64_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint64_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + kSha512K[i] + w[i];
        uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
}

void Sha512::update(const void *data, size_t len) noexcept {
    const auto *p = static_cast<const uint8_t *>(data);
    uint64_t prev_low = total_low_;
    total_low_ += static_cast<uint64_t>(len);
    if (total_low_ < prev_low) total_high_++;

    if (buf_len_ > 0) {
        size_t take = 128 - buf_len_;
        if (take > len) take = len;
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        len -= take;
        if (buf_len_ == 128) {
            transform(buf_);
            buf_len_ = 0;
        }
    }
    while (len >= 128) {
        transform(p);
        p += 128;
        len -= 128;
    }
    if (len > 0) {
        std::memcpy(buf_, p, len);
        buf_len_ = len;
    }
}

std::array<uint8_t, 64> Sha512::finalize() noexcept {
    uint8_t pad[256] = {};
    if (buf_len_ > 0) std::memcpy(pad, buf_, buf_len_);
    pad[buf_len_] = 0x80;
    size_t pad_len = (buf_len_ < 112) ? 128 : 256;
    uint64_t bits_hi = (total_high_ << 3) | (total_low_ >> 61);
    uint64_t bits_lo = total_low_ << 3;
    store_be64(pad + pad_len - 16, bits_hi);
    store_be64(pad + pad_len - 8, bits_lo);
    transform(pad);
    if (pad_len == 256) transform(pad + 128);

    std::array<uint8_t, 64> out{};
    for (int i = 0; i < 8; ++i) store_be64(out.data() + i * 8, state_[i]);
    return out;
}

std::array<uint8_t, 64> sha512(const void *data, size_t len) noexcept {
    Sha512 ctx;
    ctx.update(data, len);
    return ctx.finalize();
}

/* =========================== Ed25519 (RFC 8032) =========================== */
namespace {

using gf = int64_t[16];

constexpr gf kGf0 = {0};
constexpr gf kGf1 = {1};
/* Curve constant d = -121665 / 121666 mod (2^255 - 19) */
constexpr gf kD = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
constexpr gf kD2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
/* Base point B = (X, Y) where Y = 4/5 mod p */
constexpr gf kBX = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
constexpr gf kBY = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};
/* sqrt(-1) = 2^((p-1)/4) mod p */
constexpr gf kSqrtM1 = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};
/* Group order L = 2^252 + 27742317777372353535851937790883648493 */
constexpr uint8_t kOrderL[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
};

inline void gf_copy(gf o, const gf a) noexcept {
    std::memcpy(o, a, sizeof(gf));
}

inline void sel25519(gf p, gf q, int64_t b) noexcept {
    int64_t mask = ~(b - 1);
    for (int i = 0; i < 16; ++i) {
        int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

inline void car25519(gf o) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37LL * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

inline void gf_add(gf o, const gf a, const gf b) noexcept {
    for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
}

inline void gf_sub(gf o, const gf a, const gf b) noexcept {
    for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
}

void gf_mul(gf o, const gf a, const gf b) noexcept {
    int64_t t[31] = {};
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (int i = 0; i < 15; ++i) {
        t[i] += 38LL * t[i + 16];
    }
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car25519(o);
    car25519(o);
}

inline void gf_sqr(gf o, const gf a) noexcept {
    gf_mul(o, a, a);
}

/* Field inversion c^(p-2) mod p */
void gf_inv(gf o, const gf i_in) noexcept {
    gf c;
    gf_copy(c, i_in);
    for (int a = 253; a >= 0; --a) {
        gf_sqr(c, c);
        if (a != 2 && a != 4) gf_mul(c, c, i_in);
    }
    gf_copy(o, c);
}

/* Candidate square root a^((p-5)/8) mod p */
void gf_pow2523(gf o, const gf i_in) noexcept {
    gf c;
    gf_copy(c, i_in);
    for (int a = 250; a >= 0; --a) {
        gf_sqr(c, c);
        if (a != 1) gf_mul(c, c, i_in);
    }
    gf_copy(o, c);
}

void pack25519(uint8_t o[32], const gf n) noexcept {
    gf m, t;
    gf_copy(t, n);
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int64_t b = (m[15] >> 16) & 1;
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i]     = static_cast<uint8_t>(t[i] & 0xff);
        o[2 * i + 1] = static_cast<uint8_t>((t[i] >> 8) & 0xff);
    }
}

void unpack25519(gf o, const uint8_t n[32]) noexcept {
    for (int i = 0; i < 16; ++i) {
        o[i] = static_cast<int64_t>(n[2 * i]) + (static_cast<int64_t>(n[2 * i + 1]) << 8);
    }
    o[15] &= 0x7fff;
}

bool gf_eq(const gf a, const gf b) noexcept {
    uint8_t pa[32], pb[32];
    pack25519(pa, a);
    pack25519(pb, b);
    return ct_memeq(pa, pb, 32);
}

uint8_t gf_parity(const gf a) noexcept {
    uint8_t d[32];
    pack25519(d, a);
    return static_cast<uint8_t>(d[0] & 1U);
}

/* Extended twisted Edwards point (X : Y : Z : T) with X*Y = Z*T */
struct GePoint {
    gf x, y, z, t;
};

void ge_cswap(GePoint &p, GePoint &q, uint8_t b) noexcept {
    sel25519(p.x, q.x, b);
    sel25519(p.y, q.y, b);
    sel25519(p.z, q.z, b);
    sel25519(p.t, q.t, b);
}

void ge_add(GePoint &p, const GePoint &q) noexcept {
    gf a, b, c, d, t, e, f, g, h;
    gf_sub(a, p.y, p.x);
    gf_sub(t, q.y, q.x);
    gf_mul(a, a, t);
    gf_add(b, p.x, p.y);
    gf_add(t, q.x, q.y);
    gf_mul(b, b, t);
    gf_mul(c, p.t, q.t);
    gf_mul(c, c, kD2);
    gf_mul(d, p.z, q.z);
    gf_add(d, d, d);
    gf_sub(e, b, a);
    gf_sub(f, d, c);
    gf_add(g, d, c);
    gf_add(h, b, a);
    gf_mul(p.x, e, f);
    gf_mul(p.y, h, g);
    gf_mul(p.z, g, f);
    gf_mul(p.t, e, h);
}

void ge_scalarmult(GePoint &p, const GePoint &q, const uint8_t s[32]) noexcept {
    gf_copy(p.x, kGf0);
    gf_copy(p.y, kGf1);
    gf_copy(p.z, kGf1);
    gf_copy(p.t, kGf0);
    GePoint acc = q;
    for (int i = 255; i >= 0; --i) {
        uint8_t b = static_cast<uint8_t>((s[i >> 3] >> (i & 7)) & 1U);
        ge_cswap(p, acc, b);
        ge_add(acc, p);
        ge_add(p, p);
        ge_cswap(p, acc, b);
    }
}

void ge_scalarmult_base(GePoint &p, const uint8_t s[32]) noexcept {
    GePoint base{};
    gf_copy(base.x, kBX);
    gf_copy(base.y, kBY);
    gf_copy(base.z, kGf1);
    gf_mul(base.t, kBX, kBY);
    ge_scalarmult(p, base, s);
}

void ge_pack(uint8_t r[32], const GePoint &p) noexcept {
    gf tx, ty, zi;
    gf_inv(zi, p.z);
    gf_mul(tx, p.x, zi);
    gf_mul(ty, p.y, zi);
    pack25519(r, ty);
    r[31] ^= static_cast<uint8_t>(gf_parity(tx) << 7);
}

bool ge_unpack_neg(GePoint &r, const uint8_t p[32]) noexcept {
    gf t, chk, num, den, den2, den4, den6;
    gf_copy(r.z, kGf1);
    unpack25519(r.y, p);

    /* Reject non-canonical y >= 2^255 - 19 */
    uint8_t y_canon[32];
    pack25519(y_canon, r.y);
    y_canon[31] |= static_cast<uint8_t>(p[31] & 0x80U);
    if (!ct_memeq(y_canon, p, 32)) return false;

    gf_sqr(num, r.y);
    gf_mul(den, num, kD);
    gf_sub(num, num, r.z);       /* y^2 - 1 */
    gf_add(den, r.z, den);       /* d*y^2 + 1 */

    gf_sqr(den2, den);
    gf_sqr(den4, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);           /* num * den^7 */

    gf_pow2523(t, t);            /* (num * den^7)^((p-5)/8) */
    gf_mul(t, t, num);
    gf_mul(t, t, den);
    gf_mul(t, t, den2);          /* x = num * den^3 * (num * den^7)^((p-5)/8) */

    gf_sqr(chk, t);
    gf_mul(chk, chk, den);
    if (!gf_eq(chk, num)) {
        gf_mul(t, t, kSqrtM1);
    }
    gf_sqr(chk, t);
    gf_mul(chk, chk, den);
    if (!gf_eq(chk, num)) {
        return false;
    }

    uint8_t x_sign = static_cast<uint8_t>((p[31] >> 7) & 1U);
    if (gf_eq(t, kGf0) && x_sign == 1U) {
        return false; /* RFC 8032: x = 0 with sign bit 1 is invalid */
    }
    if (gf_parity(t) == x_sign) {
        /* We want -A = (-x, y), so negate x when parity matches +A */
        gf_sub(t, kGf0, t);
    }
    gf_copy(r.x, t);
    gf_mul(r.t, r.x, r.y);
    return true;
}

bool scalar_is_canonical(const uint8_t s[32]) noexcept {
    for (int i = 31; i >= 0; --i) {
        if (s[i] < kOrderL[i]) return true;
        if (s[i] > kOrderL[i]) return false;
    }
    return false; /* s == L is non-canonical */
}

void mod_L(uint8_t r[32], int64_t x[64]) noexcept {
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        int j = i - 32;
        int k = i - 12;
        for (; j < k; ++j) {
            x[j] += carry - 16LL * x[i] * static_cast<int64_t>(kOrderL[j - (i - 32)]);
            carry = (x[j] + 128LL) >> 8;
            x[j] -= carry << 8;
        }
        x[j] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * static_cast<int64_t>(kOrderL[j]);
        carry = x[j] >> 8;
        x[j] &= 0xff;
    }
    for (int j = 0; j < 32; ++j) {
        x[j] -= carry * static_cast<int64_t>(kOrderL[j]);
    }
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        r[i] = static_cast<uint8_t>(x[i] & 0xff);
    }
}

void reduce64_mod_L(uint8_t out[32], const uint8_t in64[64]) noexcept {
    int64_t x[64];
    for (int i = 0; i < 64; ++i) x[i] = in64[i];
    mod_L(out, x);
}

} // namespace

void ed25519_public_from_seed(const uint8_t seed[32], uint8_t out_pk[32]) noexcept {
    auto d = sha512(seed, 32);
    d[0] &= 248U;
    d[31] &= 127U;
    d[31] |= 64U;
    GePoint A{};
    ge_scalarmult_base(A, d.data());
    ge_pack(out_pk, A);
}

void ed25519_sign_detached(const uint8_t seed[32], const uint8_t pk[32],
                           const uint8_t *msg, size_t msg_len,
                           uint8_t out_sig[64]) noexcept {
    auto d = sha512(seed, 32);
    d[0] &= 248U;
    d[31] &= 127U;
    d[31] |= 64U;

    Sha512 r_ctx;
    r_ctx.update(d.data() + 32, 32);
    if (msg_len > 0) r_ctx.update(msg, msg_len);
    auto r_hash = r_ctx.finalize();
    uint8_t r_scalar[32];
    reduce64_mod_L(r_scalar, r_hash.data());

    GePoint R{};
    ge_scalarmult_base(R, r_scalar);
    ge_pack(out_sig, R);

    Sha512 h_ctx;
    h_ctx.update(out_sig, 32);
    h_ctx.update(pk, 32);
    if (msg_len > 0) h_ctx.update(msg, msg_len);
    auto hram = h_ctx.finalize();
    uint8_t k_scalar[32];
    reduce64_mod_L(k_scalar, hram.data());

    int64_t x[64] = {};
    for (int i = 0; i < 32; ++i) x[i] = r_scalar[i];
    for (int i = 0; i < 32; ++i) {
        for (int j = 0; j < 32; ++j) {
            x[i + j] += static_cast<int64_t>(k_scalar[i]) * static_cast<int64_t>(d[j]);
        }
    }
    mod_L(out_sig + 32, x);
}

bool ed25519_verify_detached(const uint8_t pk[32],
                             const uint8_t *msg, size_t msg_len,
                             const uint8_t sig[64]) noexcept {
    if (!scalar_is_canonical(sig + 32)) return false;

    GePoint negA{};
    if (!ge_unpack_neg(negA, pk)) return false;

    Sha512 h_ctx;
    h_ctx.update(sig, 32);
    h_ctx.update(pk, 32);
    if (msg_len > 0) h_ctx.update(msg, msg_len);
    auto hram = h_ctx.finalize();
    uint8_t k_scalar[32];
    reduce64_mod_L(k_scalar, hram.data());

    GePoint sB{}, kNegA{};
    ge_scalarmult_base(sB, sig + 32);
    ge_scalarmult(kNegA, negA, k_scalar);
    ge_add(sB, kNegA);

    uint8_t check_R[32];
    ge_pack(check_R, sB);
    return ct_memeq(check_R, sig, 32);
}

std::array<uint8_t, 32> pbkdf2_hmac_sha256(std::string_view password,
                                           const uint8_t *salt, size_t salt_len,
                                           uint32_t iterations) noexcept {
    std::array<uint8_t, 32> out{};
    if (iterations == 0U) iterations = 1U;
    std::vector<uint8_t> sbuf(salt_len + 4U);
    if (salt_len > 0U && salt) std::memcpy(sbuf.data(), salt, salt_len);
    sbuf[salt_len + 0U] = 0x00U;
    sbuf[salt_len + 1U] = 0x00U;
    sbuf[salt_len + 2U] = 0x00U;
    sbuf[salt_len + 3U] = 0x01U;

    auto u = hmac_sha256(password.data(), password.size(), sbuf.data(), sbuf.size());
    out = u;
    for (uint32_t i = 1U; i < iterations; ++i) {
        u = hmac_sha256(password.data(), password.size(), u.data(), u.size());
        for (size_t k = 0; k < 32U; ++k) out[k] ^= u[k];
    }
    return out;
}

bool run_crypto_selftest() noexcept {
    /* 1. FIPS 180-4 SHA-256("abc") */
    const char *abc = "abc";
    if (sha256_hex(abc, 3) != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") {
        return false;
    }

    /* 1b. PBKDF2-HMAC-SHA256("password", "salt", c=1, dkLen=32) test vector */
    const uint8_t psalt[4] = {'s', 'a', 'l', 't'};
    auto pdk = pbkdf2_hmac_sha256("password", psalt, 4, 1);
    if (to_hex(pdk.data(), pdk.size()) != "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b") {
        return false;
    }

    /* 2. RFC 6455 Sec-WebSocket-Accept test vector */
    if (websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") != "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") {
        return false;
    }

    /* 3. RFC 8032 Section 7.1 Ed25519 Test Vector 1 (empty message) & Test Vector 2 (1-byte 0x72) */
    uint8_t tv1_seed[32], tv1_pk_exp[32], tv1_sig_exp[64];
    if (!from_hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", tv1_seed, 32)) return false;
    if (!from_hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", tv1_pk_exp, 32)) return false;
    if (!from_hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                  "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b", tv1_sig_exp, 64)) return false;

    uint8_t pk[32], sig[64];
    ed25519_public_from_seed(tv1_seed, pk);
    if (!ct_memeq(pk, tv1_pk_exp, 32)) return false;
    ed25519_sign_detached(tv1_seed, pk, nullptr, 0, sig);
    if (!ct_memeq(sig, tv1_sig_exp, 64)) return false;
    if (!ed25519_verify_detached(pk, nullptr, 0, sig)) return false;

    /* 1-bit tamper check on signature MUST fail */
    sig[17] ^= 0x01U;
    if (ed25519_verify_detached(pk, nullptr, 0, sig)) return false;

    /* RFC 8032 Test Vector 2 (message = 0x72) */
    uint8_t tv2_seed[32], tv2_pk_exp[32], tv2_sig_exp[64];
    if (!from_hex("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb", tv2_seed, 32)) return false;
    if (!from_hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", tv2_pk_exp, 32)) return false;
    if (!from_hex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                  "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00", tv2_sig_exp, 64)) return false;
    const uint8_t msg2[1] = {0x72};
    ed25519_public_from_seed(tv2_seed, pk);
    if (!ct_memeq(pk, tv2_pk_exp, 32)) return false;
    ed25519_sign_detached(tv2_seed, pk, msg2, 1, sig);
    if (!ct_memeq(sig, tv2_sig_exp, 64)) return false;
    if (!ed25519_verify_detached(pk, msg2, 1, sig)) return false;

    /* 1-bit tamper check on message MUST fail */
    const uint8_t bad_msg2[1] = {0x73};
    if (ed25519_verify_detached(pk, bad_msg2, 1, sig)) return false;

    return true;
}

} // namespace chrono::crypto
