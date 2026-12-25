/*
 * ChronoOS Clean-Room Sovereign Cryptographic Primitives
 * Copyright (c) 2026 ChronoOS Project. C++20 Clean-Room Implementation (0 GPL/LGPL).
 *
 * Algorithms implemented without external dependencies:
 *   - SHA-1        (FIPS 180-4 — used strictly for RFC 6455 Sec-WebSocket-Accept)
 *   - SHA-256      (FIPS 180-4 — streaming & single-shot artifact/OTA hashing)
 *   - HMAC-SHA256  (RFC 2104  — RBAC Bearer tokens & WAN coordinator authentication)
 *   - SHA-512      (FIPS 180-4 — Ed25519 hash core)
 *   - Ed25519      (RFC 8032  — detached signature verification & keypair/signing)
 *   - Constant-time comparison, Hex, Base64, and Base64URL codecs
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace chrono::crypto {

/* Constant-time byte comparison */
bool ct_memeq(const void *a, const void *b, size_t len) noexcept;

/* Hex & Base64 / Base64URL encoding-decoding */
std::string to_hex(const uint8_t *data, size_t len);
bool from_hex(std::string_view hex, uint8_t *out, size_t expected_len) noexcept;

std::string base64_encode(const uint8_t *data, size_t len);
std::string base64url_encode(const uint8_t *data, size_t len);
bool base64url_decode(std::string_view in, std::vector<uint8_t> &out);

/* SHA-1 (RFC 6455 WebSocket handshake only) */
std::array<uint8_t, 20> sha1(const void *data, size_t len) noexcept;
std::string websocket_accept_key(std::string_view client_key);

/* Streaming SHA-256 */
class Sha256 {
public:
    Sha256() noexcept;
    void reset() noexcept;
    void update(const void *data, size_t len) noexcept;
    std::array<uint8_t, 32> finalize() noexcept;

private:
    void transform(const uint8_t block[64]) noexcept;
    uint32_t state_[8];
    uint64_t total_bytes_;
    uint8_t  buf_[64];
    size_t   buf_len_;
};

std::array<uint8_t, 32> sha256(const void *data, size_t len) noexcept;
std::string sha256_hex(const void *data, size_t len);
bool sha256_file(const char *path, std::array<uint8_t, 32> &out_digest) noexcept;

/* HMAC-SHA256 */
std::array<uint8_t, 32> hmac_sha256(const void *key, size_t key_len,
                                    const void *data, size_t data_len) noexcept;

/* PBKDF2-HMAC-SHA256 (RFC 2898 / RFC 8018 — password hashing, 0 plaintext on disk) */
std::array<uint8_t, 32> pbkdf2_hmac_sha256(std::string_view password,
                                           const uint8_t *salt, size_t salt_len,
                                           uint32_t iterations = 15000) noexcept;

/* Streaming SHA-512 */
class Sha512 {
public:
    Sha512() noexcept;
    void reset() noexcept;
    void update(const void *data, size_t len) noexcept;
    std::array<uint8_t, 64> finalize() noexcept;

private:
    void transform(const uint8_t block[128]) noexcept;
    uint64_t state_[8];
    uint64_t total_low_;
    uint64_t total_high_;
    uint8_t  buf_[128];
    size_t   buf_len_;
};

std::array<uint8_t, 64> sha512(const void *data, size_t len) noexcept;

/* Ed25519 (RFC 8032) */
void ed25519_public_from_seed(const uint8_t seed[32], uint8_t out_pk[32]) noexcept;
void ed25519_sign_detached(const uint8_t seed[32], const uint8_t pk[32],
                           const uint8_t *msg, size_t msg_len,
                           uint8_t out_sig[64]) noexcept;
bool ed25519_verify_detached(const uint8_t pk[32],
                             const uint8_t *msg, size_t msg_len,
                             const uint8_t sig[64]) noexcept;

/* Startup RFC 8032 + SHA-256 + HMAC-SHA256 self-test */
bool run_crypto_selftest() noexcept;

} // namespace chrono::crypto
