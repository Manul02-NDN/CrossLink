/*
 * ChronoFabric v1 (CFAB1) — Centralized Multi-PC LAN Audio Device Inventory & Matrix Protocol
 * Shared Clean-Room MIT Header for ChronoOS v1.6.0 (Linux musl) & CrossLink v1.3.0 (Windows/macOS/Linux).
 *
 * UDP Port: :50217 (HMAC-SHA256-64 authenticated + monotonic seq_nonce anti-replay)
 */
#ifndef CHRONO_FABRIC_H
#define CHRONO_FABRIC_H

#include "chrono_tandem.h"

#include <stddef.h>
#include <stdint.h>

#define CHRONO_PORT_FABRIC              50217U
#define CHRONO_FABRIC_MCAST_ADDR        "239.255.50.200"
#define CHRONO_CFAB_MAGIC_0             'C'
#define CHRONO_CFAB_MAGIC_1             'F'
#define CHRONO_CFAB_MAGIC_2             'A'
#define CHRONO_CFAB_MAGIC_3             'B'
#define CHRONO_CFAB_VERSION             1U

#define CHRONO_CFAB_TYPE_HEARTBEAT      1U
#define CHRONO_CFAB_TYPE_ROUTE_CMD      2U
#define CHRONO_CFAB_TYPE_ACK            3U
#define CHRONO_CFAB_TYPE_SERVER_ANNOUNCE 4U
#define CHRONO_CFAB_TYPE_DISCOVER_NOW   5U
#define CHRONO_CFAB_TYPE_NODE_INVENTORY 6U

#define CHRONO_CFAB_FLAG_HMAC64         0x01U
#define CHRONO_CFAB_FLAG_ALLOW_CENTRAL  0x02U

#define CHRONO_FABRIC_MAX_NODES         16U
#define CHRONO_FABRIC_MAX_DEVS_PER_NODE 24U
#define CHRONO_FABRIC_MAX_ROUTES        512U
#define CHRONO_FABRIC_LOCAL_SLOTS       8U
#define CHRONO_FABRIC_TTL_SEC           6U

#define CHRONO_ROUTE_FLAG_ACTIVE        0x01U
#define CHRONO_ROUTE_FLAG_MUTE          0x02U
#define CHRONO_ROUTE_FLAG_PHASE_INV     0x04U

#ifdef __cplusplus
#include <cstring>

namespace chrono::fabric {

enum class DeviceKind : uint8_t {
    VirtualSystemShm    = 0,
    VirtualDawDirect    = 1,
    VirtualBroadcastTap = 2,
    PhysicalWasapi      = 3,
    PhysicalAsio        = 4,
    PhysicalLoopback    = 5,
    PhysicalCoreAudio   = 6,
    PhysicalAlsa        = 7
};

struct FabricDeviceInfo {
    uint8_t  dev_id          = 0u;
    uint8_t  kind            = 0u;
    uint16_t in_channels     = 0u;
    uint16_t out_channels    = 0u;
    uint8_t  is_attached     = 0u;
    uint8_t  is_primary_out  = 0u;
    uint8_t  is_clock_master = 0u;
    uint8_t  reserved        = 0u;
    int16_t  asrc_ppm_x10    = 0;
    int16_t  peak_dbfs_q1    = -1200;
    char     name[48]{};
    char     backend[24]{};
};

struct FabricRouteSpec {
    uint32_t route_id       = 0u;
    char     src_node[32]{};
    uint8_t  src_dev_id     = 0u;
    uint16_t src_ch         = 0u;
    char     dst_node[32]{};
    uint8_t  dst_dev_id     = 0u;
    uint16_t dst_ch         = 0u;
    int16_t  gain_db_x10    = 0; /* -600..+120; 0 = Unity bit-exact */
    uint8_t  flags          = CHRONO_ROUTE_FLAG_ACTIVE;
    int16_t  trunk_tx_ch    = -1; /* >=0 when crossing LAN */
    int16_t  trunk_rx_ch    = -1;
    char     label[24]{};
};

/*
 * Compact CFAB1 Wire Header (24 bytes Little-Endian) followed by payload[payload_len]
 * and optional 8-byte HMAC-SHA256-64 trailer when (flags & CHRONO_CFAB_FLAG_HMAC64).
 */
struct CfabHeader {
    uint8_t  magic[4];    /* "CFAB" */
    uint8_t  version;     /* 1 */
    uint8_t  msg_type;    /* CHRONO_CFAB_TYPE_* */
    uint16_t flags;       /* CHRONO_CFAB_FLAG_* */
    uint64_t seq_nonce;   /* monotonic anti-replay counter */
    uint32_t node_hash;   /* FNV-1a 32-bit hash of node_id */
    uint16_t payload_len; /* bytes following header (excluding 8-byte HMAC) */
    uint16_t device_cnt;  /* number of devices in node */
};

constexpr size_t kCfabHeaderBytes = 24u;

inline uint32_t fnv1a_32(const char *s) noexcept {
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (; *s; ++s) {
        h ^= static_cast<uint8_t>(*s);
        h *= 16777619u;
    }
    return h;
}

inline size_t pack_cfab_packet(uint8_t *out, size_t out_cap,
                               uint8_t msg_type, uint16_t flags,
                               uint64_t seq_nonce, const char *node_id,
                               uint16_t device_cnt,
                               const uint8_t *payload, uint16_t payload_len,
                               const uint8_t *key32) noexcept {
    const bool use_hmac = (key32 != nullptr);
    const size_t total = kCfabHeaderBytes + payload_len + (use_hmac ? CHRONO_HMAC64_BYTES : 0u);
    if (!out || out_cap < total) return 0u;
    out[0] = CHRONO_CFAB_MAGIC_0;
    out[1] = CHRONO_CFAB_MAGIC_1;
    out[2] = CHRONO_CFAB_MAGIC_2;
    out[3] = CHRONO_CFAB_MAGIC_3;
    out[4] = CHRONO_CFAB_VERSION;
    out[5] = msg_type;
    const uint16_t eff_flags = static_cast<uint16_t>(flags | (use_hmac ? CHRONO_CFAB_FLAG_HMAC64 : 0u));
    chrono::tandem::store_le16(out + 6, eff_flags);
    chrono::tandem::store_le64(out + 8, seq_nonce);
    chrono::tandem::store_le32(out + 16, fnv1a_32(node_id));
    chrono::tandem::store_le16(out + 20, payload_len);
    chrono::tandem::store_le16(out + 22, device_cnt);
    if (payload_len > 0u && payload) {
        std::memcpy(out + kCfabHeaderBytes, payload, payload_len);
    }
    if (use_hmac) {
        chrono::tandem::hmac_sha256_64(key32, out, kCfabHeaderBytes + payload_len,
                                       out + kCfabHeaderBytes + payload_len);
    }
    return total;
}

inline bool verify_cfab_packet(const uint8_t *buf, size_t len,
                               const uint8_t *key32, bool require_hmac,
                               CfabHeader &hdr_out,
                               const uint8_t **payload_out) noexcept {
    if (!buf || len < kCfabHeaderBytes) return false;
    if (buf[0] != CHRONO_CFAB_MAGIC_0 || buf[1] != CHRONO_CFAB_MAGIC_1 ||
        buf[2] != CHRONO_CFAB_MAGIC_2 || buf[3] != CHRONO_CFAB_MAGIC_3) return false;
    if (buf[4] != CHRONO_CFAB_VERSION) return false;

    hdr_out.magic[0] = buf[0]; hdr_out.magic[1] = buf[1];
    hdr_out.magic[2] = buf[2]; hdr_out.magic[3] = buf[3];
    hdr_out.version     = buf[4];
    hdr_out.msg_type    = buf[5];
    hdr_out.flags       = chrono::tandem::load_le16(buf + 6);
    hdr_out.seq_nonce   = chrono::tandem::load_le64(buf + 8);
    hdr_out.node_hash   = chrono::tandem::load_le32(buf + 16);
    hdr_out.payload_len = chrono::tandem::load_le16(buf + 20);
    hdr_out.device_cnt  = chrono::tandem::load_le16(buf + 22);

    const bool has_hmac = (hdr_out.flags & CHRONO_CFAB_FLAG_HMAC64) != 0u;
    if (require_hmac && !has_hmac) return false;
    const size_t expected = kCfabHeaderBytes + hdr_out.payload_len + (has_hmac ? CHRONO_HMAC64_BYTES : 0u);
    if (len < expected) return false;
    if (has_hmac && key32 != nullptr) {
        uint8_t calc[CHRONO_HMAC64_BYTES]{};
        chrono::tandem::hmac_sha256_64(key32, buf, kCfabHeaderBytes + hdr_out.payload_len, calc);
        uint8_t diff = 0u;
        for (size_t i = 0u; i < CHRONO_HMAC64_BYTES; ++i) {
            diff |= static_cast<uint8_t>(calc[i] ^ buf[kCfabHeaderBytes + hdr_out.payload_len + i]);
        }
        if (diff != 0u) return false;
    }
    if (payload_out) *payload_out = buf + kCfabHeaderBytes;
    return true;
}

} /* namespace chrono::fabric */
#endif
#endif /* CHRONO_FABRIC_H */
