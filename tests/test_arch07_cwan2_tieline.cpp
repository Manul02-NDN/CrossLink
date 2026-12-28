/*
 * test_arch07_cwan2_tieline — ARCH-07 CrossLink WAN Tie-Line (CWAN2) verification:
 *   1) RFC 8439 §2.8.2 ChaCha20-Poly1305 AEAD test vector exact match
 *   2) Tamper rejection (ciphertext, AAD, tag) without advancing anti-replay window
 *   3) Monotonic 64-bit nonce anti-replay rejection (duplicate & stale outside window)
 *   4) RFC 5389 STUN Binding Request build + XOR-MAPPED-ADDRESS IPv4 decode
 *   5) XOR-FEC single-packet loss recovery (bit-exact variable-length payload)
 *   6) Adaptive audio tiering (ulac256 L1 -> L2 -> L3 -> PCM16 fallback -> recovery)
 *   7) Strict rt_alloc == 0 across all TX/RX/STUN/FEC/crypto hot paths
 */
#include "lanvid/cwan2_crypto.hpp"
#include "lanvid/cwan2_tieline.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {

thread_local bool g_rt_guard = false;
std::atomic<uint64_t> g_rt_allocs{0u};

struct RtScope {
    RtScope() noexcept { g_rt_guard = true; }
    ~RtScope() noexcept { g_rt_guard = false; }
};

} /* namespace */

void *operator new(std::size_t n) {
    if (g_rt_guard) g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    if (void *p = std::malloc(n != 0u ? n : 1u)) return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t n) {
    if (g_rt_guard) g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    if (void *p = std::malloc(n != 0u ? n : 1u)) return p;
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

using namespace lanvid::cwan2;

int main() {
    int fails = 0;
    auto check = [&](bool cond, const char *msg) {
        if (!cond) {
            std::printf("FAIL: %s\n", msg);
            ++fails;
        }
    };

    /* 1. RFC 8439 §2.8.2 ChaCha20-Poly1305 AEAD vector + rt_alloc == 0 */
    {
        RtScope rt;
        check(rfc8439_selftest(), "RFC 8439 §2.8.2 ChaCha20-Poly1305 vector match");
    }

    /* 2. STUN RFC 5389 Binding Request & XOR-MAPPED-ADDRESS decode (RFC 5737 TEST-NET-3 203.0.113.42:51820) */
    {
        RtScope rt;
        const uint8_t txn[12] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC };
        uint8_t req[64]{};
        const size_t req_len = StunCodec::build_binding_request(txn, req, sizeof(req));
        check(req_len == 20u, "STUN Binding Request length == 20");
        check(StunCodec::is_stun_packet(req, req_len), "STUN Binding Request recognized");

        constexpr uint32_t kTestIpBe = 0xCB00712Au; /* 203.0.113.42 (RFC 5737 TEST-NET-3) */
        constexpr uint16_t kTestPort = 51820u;
        uint8_t resp[64]{};
        const size_t resp_len = StunCodec::build_binding_response_ipv4(txn, kTestIpBe, kTestPort, resp, sizeof(resp));
        check(resp_len == 32u, "STUN Binding Response length == 32");

        StunMappedAddress mapped{};
        check(StunCodec::parse_binding_response(resp, resp_len, txn, mapped), "STUN XOR-MAPPED-ADDRESS parsed");
        check(mapped.valid && mapped.family == 0x01u, "STUN family IPv4 valid");
        check(mapped.ipv4_be == kTestIpBe, "STUN XOR-MAPPED-ADDRESS IPv4 exact match");
        check(mapped.port == kTestPort, "STUN XOR-MAPPED-ADDRESS port exact match");

        /* Wrong transaction ID must be rejected */
        const uint8_t bad_txn[12] = { 0xFF };
        StunMappedAddress bad_mapped{};
        check(!StunCodec::parse_binding_response(resp, resp_len, bad_txn, bad_mapped),
              "STUN mismatched transaction ID rejected");
    }

    /* 3. CWAN2 P2P Tie-Line: Encrypt/Decrypt, Tamper Rejection, Anti-Replay, XOR-FEC Recovery */
    Cwan2TieLine tx_node;
    Cwan2TieLine rx_node;
    const uint8_t psk[kKeyBytes] = {
        0x42, 0x73, 0x19, 0xA4, 0x5C, 0xE1, 0x08, 0x9F,
        0x33, 0x6A, 0xD2, 0x7B, 0x11, 0x8E, 0xC5, 0x40,
        0x91, 0x2F, 0x67, 0xB8, 0x0D, 0x54, 0xE9, 0x3A,
        0x7C, 0x15, 0xA2, 0x4E, 0x86, 0xF3, 0x0B, 0x59
    };
    tx_node.configure(psk, 0xA1B2C3D4u, 0xD4C3B2A1u, 4u);
    rx_node.configure(psk, 0xD4C3B2A1u, 0xA1B2C3D4u, 4u);

    {
        RtScope rt;

        /* Build 4 variable-length audio payloads (group_size = 4) + 1 XOR-FEC parity packet */
        uint8_t pt[4][128]{};
        const uint16_t lens[4] = { 96u, 112u, 80u, 104u };
        uint8_t wire[5][kCwan2MaxPacket]{};
        size_t  wire_len[5]{};

        for (int i = 0; i < 4; ++i) {
            for (uint16_t j = 0u; j < lens[i]; ++j) {
                pt[i][j] = static_cast<uint8_t>((i * 37u + j * 13u + 5u) & 0xFFu);
            }
            bool fec_ready = false;
            wire_len[i] = tx_node.encrypt_audio_packet(pt[i], lens[i], 2u, wire[i], sizeof(wire[i]), fec_ready);
            check(wire_len[i] == kCwan2HeaderBytes + lens[i] + kTagBytes, "Encrypted packet size exact");
            check(fec_ready == (i == 3), "XOR-FEC parity signaled after K=4 data packets");
        }
        wire_len[4] = tx_node.emit_fec_packet(2u, wire[4], sizeof(wire[4]));
        check(wire_len[4] > kCwan2HeaderBytes + kTagBytes, "XOR-FEC parity packet emitted");

        /* Tamper test on packet 0: flip ciphertext, AAD, and tag — MUST all reject & NOT advance replay window */
        uint8_t tampered[kCwan2MaxPacket]{};
        std::memcpy(tampered, wire[0], wire_len[0]);
        tampered[kCwan2HeaderBytes + 5] ^= 0x01u; /* flip ciphertext */
        check(rx_node.ingest_datagram(tampered, wire_len[0], 1000u) == RxResult::kErrAuthFailed,
              "Tampered ciphertext rejected");

        std::memcpy(tampered, wire[0], wire_len[0]);
        tampered[6] ^= 0x01u; /* flip AAD tier byte */
        check(rx_node.ingest_datagram(tampered, wire_len[0], 1000u) == RxResult::kErrAuthFailed,
              "Tampered AAD rejected");

        std::memcpy(tampered, wire[0], wire_len[0]);
        tampered[wire_len[0] - 1u] ^= 0x80u; /* flip Poly1305 tag */
        check(rx_node.ingest_datagram(tampered, wire_len[0], 1000u) == RxResult::kErrAuthFailed,
              "Tampered Poly1305 tag rejected");

        /* Original packet 0 MUST still succeed (anti-replay window untouched by tampered attempts) */
        check(rx_node.ingest_datagram(wire[0], wire_len[0], 5000u) == RxResult::kAudioBuffered,
              "Authentic packet 0 accepted after tampered attempts");

        /* Replay of packet 0 MUST be rejected */
        check(rx_node.ingest_datagram(wire[0], wire_len[0], 5100u) == RxResult::kErrReplay,
              "Replayed packet 0 rejected");

        /* Feed packet 1, DROP packet 2, feed packet 3, then feed XOR-FEC parity (wire[4]) */
        check(rx_node.ingest_datagram(wire[1], wire_len[1], 10000u) == RxResult::kAudioBuffered,
              "Packet 1 buffered");
        /* wire[2] intentionally dropped! */
        check(rx_node.ingest_datagram(wire[3], wire_len[3], 20000u) == RxResult::kAudioBuffered,
              "Packet 3 buffered");
        check(rx_node.ingest_datagram(wire[4], wire_len[4], 21000u) == RxResult::kFecRecoveredAudio,
              "XOR-FEC recovered dropped packet 2");
        check(rx_node.stats().rx_fec_recovered == 1u, "rx_fec_recovered == 1");

        /* Pop all 4 frames in exact sequence order 1..4 and verify bit-exact payloads (including recovered #2!) */
        for (int i = 0; i < 4; ++i) {
            AdaptiveJitterBuffer::Frame f{};
            check(rx_node.pop_audio_frame(f), "Jitter buffer popped frame in order");
            check(f.seq == static_cast<uint64_t>(i + 1), "Popped frame sequence exact");
            check(f.len == lens[i], "Popped frame length exact");
            check(std::memcmp(f.data, pt[i], lens[i]) == 0, "Popped frame payload bit-exact");
        }

        /* 4. Adaptive Audio Tier Switching (L1 -> L2 -> L3 -> PCM16 fallback -> L3 -> L2 -> L1) */
        check(tx_node.current_tier() == AudioTier::kUlacL1_Lossless, "Initial tier == ULAC L1");
        const WanLinkMetrics severe{ 7.5f, 30000u, 180000u };
        for (int k = 0; k < 2; ++k) tx_node.update_link_metrics(severe);
        check(tx_node.current_tier() == AudioTier::kUlacL2_Studio, "Tier stepped down L1 -> L2");
        for (int k = 0; k < 2; ++k) tx_node.update_link_metrics(severe);
        check(tx_node.current_tier() == AudioTier::kUlacL3_WanCompact, "Tier stepped down L2 -> L3");
        for (int k = 0; k < 2; ++k) tx_node.update_link_metrics(severe);
        check(tx_node.current_tier() == AudioTier::kPcm16Fallback, "Tier stepped down L3 -> PCM16 fallback");

        const WanLinkMetrics clean{ 0.0f, 1200u, 18000u };
        for (int k = 0; k < 18; ++k) tx_node.update_link_metrics(clean);
        check(tx_node.current_tier() == AudioTier::kUlacL1_Lossless, "Tier recovered back to ULAC L1");

        /* Stale replay test outside 64-packet window */
        AntiReplayWindow w;
        check(w.accept(1u), "Window accept seq 1");
        check(w.accept(100u), "Window accept seq 100");
        check(!w.accept(30u), "Window rejects stale seq 30 (outside 64-packet window)");
        check(w.accept(99u), "Window accepts in-window out-of-order seq 99");
        check(!w.accept(99u), "Window rejects duplicate seq 99");
    }

    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);
    check(rt_allocs == 0u, "Strict rt_alloc == 0 across all CWAN2 hot paths");

    std::printf("test_arch07_cwan2_tieline: fails=%d rt_alloc=%llu\n",
                fails, static_cast<unsigned long long>(rt_allocs));
    return fails == 0 ? 0 : 1;
}
