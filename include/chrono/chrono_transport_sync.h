/*
 * Chrono Transport Sync Protocol v1 (CTRP1) — Bidirectional Sample-Locked Transport & Setlist Sync
 * Copyright (c) 2026 ChronoOS Contributors. Licensed under the MIT License.
 *
 * UDP Port: :50216 (HMAC-SHA256-64 authenticated + monotonic seq_nonce anti-replay)
 * Shared across ChronoOS v1.7.0 (Xeon) and CrossLink v1.4.0 (Windows/macOS/Linux),
 * ready for BroadcastDAW & obs-lanvid transport lock on Step B.
 */
#ifndef CHRONO_TRANSPORT_SYNC_H
#define CHRONO_TRANSPORT_SYNC_H

#include "chrono_tandem.h"

#include <stddef.h>
#include <stdint.h>

#define CHRONO_PORT_TRANSPORT_SYNC   50216U
#define CHRONO_CTRP_MAGIC_0          'C'
#define CHRONO_CTRP_MAGIC_1          'T'
#define CHRONO_CTRP_MAGIC_2          'R'
#define CHRONO_CTRP_MAGIC_3          'P'
#define CHRONO_CTRP_VERSION          1U

#define CHRONO_CTRP_FLAG_HMAC64      0x01U
#define CHRONO_CTRP_FLAG_PLAYING     0x02U
#define CHRONO_CTRP_FLAG_RECORDING   0x04U
#define CHRONO_CTRP_FLAG_LOOPING     0x08U
#define CHRONO_CTRP_FLAG_ON_AIR      0x10U

#define CHRONO_CTRP_CMD_TELEMETRY    0U
#define CHRONO_CTRP_CMD_PLAY         1U
#define CHRONO_CTRP_CMD_STOP         2U
#define CHRONO_CTRP_CMD_PAUSE        3U
#define CHRONO_CTRP_CMD_SEEK_SAMPLE  4U
#define CHRONO_CTRP_CMD_JUMP_MARKER  5U
#define CHRONO_CTRP_CMD_REC_START    6U
#define CHRONO_CTRP_CMD_REC_STOP     7U

#ifdef __cplusplus
namespace chrono::transport {

struct CtrpPacket {
    uint8_t  version           = CHRONO_CTRP_VERSION;
    uint8_t  cmd               = CHRONO_CTRP_CMD_TELEMETRY;
    uint16_t flags             = 0u;
    uint64_t seq_nonce         = 0u;
    uint64_t playhead_sample   = 0u;
    uint64_t chrono_anchor_ns  = 0u;
    uint32_t sample_rate       = 48000u;
    uint32_t bpm_x100          = 12000u;
    uint8_t  time_sig_num      = 4u;
    uint8_t  time_sig_den      = 4u;
    uint16_t active_marker_idx = 0u;
};

constexpr size_t kCtrpPayloadBytes = 44u; /* fixed Little-Endian wire body before 8-byte HMAC */
constexpr size_t kCtrpSignedBytes  = kCtrpPayloadBytes + CHRONO_HMAC64_BYTES; /* 52 bytes */

inline size_t pack_ctrp(uint8_t *out, size_t cap, const CtrpPacket &p, const uint8_t *key32) noexcept {
    const bool use_hmac = (key32 != nullptr);
    const size_t total = kCtrpPayloadBytes + (use_hmac ? CHRONO_HMAC64_BYTES : 0u);
    if (!out || cap < total) return 0u;
    out[0] = CHRONO_CTRP_MAGIC_0;
    out[1] = CHRONO_CTRP_MAGIC_1;
    out[2] = CHRONO_CTRP_MAGIC_2;
    out[3] = CHRONO_CTRP_MAGIC_3;
    out[4] = CHRONO_CTRP_VERSION;
    out[5] = p.cmd;
    const uint16_t fl = static_cast<uint16_t>(p.flags | (use_hmac ? CHRONO_CTRP_FLAG_HMAC64 : 0u));
    chrono::tandem::store_le16(out + 6,  fl);
    chrono::tandem::store_le64(out + 8,  p.seq_nonce);
    chrono::tandem::store_le64(out + 16, p.playhead_sample);
    chrono::tandem::store_le64(out + 24, p.chrono_anchor_ns);
    chrono::tandem::store_le32(out + 32, p.sample_rate);
    chrono::tandem::store_le32(out + 36, p.bpm_x100);
    out[40] = p.time_sig_num;
    out[41] = p.time_sig_den;
    chrono::tandem::store_le16(out + 42, p.active_marker_idx);
    if (use_hmac) {
        chrono::tandem::hmac_sha256_64(key32, out, kCtrpPayloadBytes, out + kCtrpPayloadBytes);
    }
    return total;
}

inline bool verify_ctrp(const uint8_t *buf, size_t len, const uint8_t *key32, bool require_hmac, CtrpPacket &out) noexcept {
    if (!buf || len < kCtrpPayloadBytes) return false;
    if (buf[0] != CHRONO_CTRP_MAGIC_0 || buf[1] != CHRONO_CTRP_MAGIC_1 ||
        buf[2] != CHRONO_CTRP_MAGIC_2 || buf[3] != CHRONO_CTRP_MAGIC_3 ||
        buf[4] != CHRONO_CTRP_VERSION) return false;
    const uint16_t fl = chrono::tandem::load_le16(buf + 6);
    const bool has_hmac = (fl & CHRONO_CTRP_FLAG_HMAC64) != 0u;
    if (require_hmac && !has_hmac) return false;
    if (has_hmac) {
        if (len < kCtrpSignedBytes) return false;
        if (key32 != nullptr) {
            uint8_t calc[CHRONO_HMAC64_BYTES]{};
            chrono::tandem::hmac_sha256_64(key32, buf, kCtrpPayloadBytes, calc);
            uint8_t diff = 0u;
            for (size_t i = 0u; i < CHRONO_HMAC64_BYTES; ++i)
                diff |= static_cast<uint8_t>(calc[i] ^ buf[kCtrpPayloadBytes + i]);
            if (diff != 0u) return false;
        }
    }
    out.version           = buf[4];
    out.cmd               = buf[5];
    out.flags             = fl;
    out.seq_nonce         = chrono::tandem::load_le64(buf + 8);
    out.playhead_sample   = chrono::tandem::load_le64(buf + 16);
    out.chrono_anchor_ns  = chrono::tandem::load_le64(buf + 24);
    out.sample_rate       = chrono::tandem::load_le32(buf + 32);
    out.bpm_x100          = chrono::tandem::load_le32(buf + 36);
    out.time_sig_num      = buf[40];
    out.time_sig_den      = buf[41];
    out.active_marker_idx = chrono::tandem::load_le16(buf + 42);
    return true;
}

} /* namespace chrono::transport */
#endif
#endif /* CHRONO_TRANSPORT_SYNC_H */
