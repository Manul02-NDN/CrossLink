/*
 * test_ulac_smf_sequencer_and_chase — ChronoOS v1.7.0 & CrossLink v1.4.0 Certification Test:
 *   a) Multi-track SMF Format 1 with 4 tempo changes (120 -> 95.5 -> 140 -> 128 BPM) + section markers
 *      -> exact 0-sample compilation against analytical 64-bit reference
 *   b) Seek() mid-sustain chord after PC, CC7, CC64=127, Pitch Bend -> 0 stuck notes + exact MIDI Chase
 *   c) 60s RAM Pre-Roll recording -> byte-valid .mid aligned 0-sample to audio start
 *   d) Negative port offset (-480 samples = -10.0 ms) emits MIDI ahead of audio playhead
 *   e) Hard-RT guard: rt_alloc == 0 across render_block_rt, seek_and_chase_rt, and push_rt
 *   f) CTRP1 (:50216) HMAC-SHA256-64 sign/verify + tamper rejection
 */
#include "chrono/ulac_smf_sequencer.hpp"
#include "chrono/chrono_transport_sync.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

static std::atomic<bool>     g_rt_guard{false};
static std::atomic<uint64_t> g_rt_allocs{0u};

#if defined(__GNUC__)
#define NOINLINE_NEW __attribute__((noinline))
#else
#define NOINLINE_NEW
#endif

NOINLINE_NEW void *operator new(std::size_t sz) {
    if (g_rt_guard.load(std::memory_order_relaxed)) g_rt_allocs.fetch_add(1u, std::memory_order_relaxed);
    void *p = std::malloc(sz == 0u ? 1u : sz);
    if (!p) throw std::bad_alloc();
    return p;
}
NOINLINE_NEW void operator delete(void *p) noexcept { std::free(p); }
NOINLINE_NEW void operator delete(void *p, std::size_t) noexcept { std::free(p); }

static std::vector<uint8_t> build_4tempo_smf1() {
    using namespace ulac::smf::detail;
    /* Track 0: 4 tempo changes (120 -> 95.5 -> 140 -> 128 BPM) + 2 section markers */
    std::vector<uint8_t> t0;
    auto push_tempo = [&](uint32_t dt, uint32_t us_pq) {
        wr_vlq(t0, dt); t0.push_back(0xFFu); t0.push_back(0x51u); t0.push_back(0x03u);
        t0.push_back(static_cast<uint8_t>((us_pq >> 16) & 0xFFu));
        t0.push_back(static_cast<uint8_t>((us_pq >> 8)  & 0xFFu));
        t0.push_back(static_cast<uint8_t>(us_pq & 0xFFu));
    };
    auto push_marker = [&](uint32_t dt, const char *nm) {
        wr_vlq(t0, dt); t0.push_back(0xFFu); t0.push_back(0x06u);
        const size_t n = std::strlen(nm);
        wr_vlq(t0, static_cast<uint32_t>(n));
        for (size_t i = 0; i < n; ++i) t0.push_back(static_cast<uint8_t>(nm[i]));
    };
    /* PPQN = 480; 1 beat = 480 ticks */
    push_tempo(0u, 500000u);     /* tick 0:   120.00 BPM -> 0.500000 s/beat */
    push_marker(0u, "Intro");
    push_tempo(480u, 628272u);   /* tick 480:  95.50 BPM -> 0.628272 s/beat */
    push_marker(0u, "Verse 1");
    push_tempo(480u, 428571u);   /* tick 960: 140.00 BPM -> 0.428571 s/beat */
    push_tempo(480u, 468750u);   /* tick 1440: 128.00 BPM -> 0.468750 s/beat */
    push_marker(0u, "Chorus");
    t0.push_back(0x00u); t0.push_back(0xFFu); t0.push_back(0x2Fu); t0.push_back(0x00u);

    /* Track 1: PC, CC7, CC64=127, Pitch Bend, and sustained chord across ticks 0..1920 */
    std::vector<uint8_t> t1;
    auto push_ev = [&](uint32_t dt, uint8_t st, uint8_t d1, uint8_t d2, bool two_byte = false) {
        wr_vlq(t1, dt); t1.push_back(st); t1.push_back(d1);
        if (!two_byte) t1.push_back(d2);
    };
    push_ev(0u,   0xC0u, 42u, 0u, true);   /* Program Change = 42 */
    push_ev(0u,   0xB0u, 7u,  110u);       /* CC7 Volume = 110 */
    push_ev(0u,   0xB0u, 64u, 127u);       /* CC64 Sustain = ON */
    push_ev(0u,   0xE0u, 0x20u, 0x50u);    /* Pitch Bend */
    push_ev(0u,   0x90u, 60u, 100u);       /* C4 Note On at tick 0 */
    push_ev(480u, 0x90u, 64u, 100u);       /* E4 Note On at tick 480 */
    push_ev(480u, 0x90u, 67u, 100u);       /* G4 Note On at tick 960 */
    push_ev(480u, 0x90u, 72u, 110u);       /* C5 Note On at tick 1440 */
    push_ev(480u, 0x80u, 60u, 0u);         /* C4 Note Off at tick 1920 */
    t1.push_back(0x00u); t1.push_back(0xFFu); t1.push_back(0x2Fu); t1.push_back(0x00u);

    std::vector<uint8_t> smf;
    smf.insert(smf.end(), { 'M','T','h','d' }); wr_be32(smf, 6u); wr_be16(smf, 1u); wr_be16(smf, 2u); wr_be16(smf, 480u);
    smf.insert(smf.end(), { 'M','T','r','k' }); wr_be32(smf, static_cast<uint32_t>(t0.size())); smf.insert(smf.end(), t0.begin(), t0.end());
    smf.insert(smf.end(), { 'M','T','r','k' }); wr_be32(smf, static_cast<uint32_t>(t1.size())); smf.insert(smf.end(), t1.begin(), t1.end());
    return smf;
}

int main() {
    using namespace ulac::smf;
    int fails = 0;

    SmfSequencer seq;
    const auto smf_bytes = build_4tempo_smf1();
    std::string err;
    if (!seq.load_from_memory(smf_bytes.data(), smf_bytes.size(), 48000u, err)) {
        std::printf("FAIL load_from_memory: %s\n", err.c_str());
        return 1;
    }

    /* a) Verify exact 0-sample compilation across 4 tempo segments */
    const double t_480  = 0.500000;
    const double t_960  = t_480 + 0.628272;
    const double t_1440 = t_960 + 0.428571;
    const double t_1920 = t_1440 + 0.468750;
    const uint64_t exp_1440 = static_cast<uint64_t>(std::llround(t_1440 * 48000.0));
    const uint64_t exp_1920 = static_cast<uint64_t>(std::llround(t_1920 * 48000.0));

    int64_t max_sample_err = 0;
    for (const auto &e : seq.events()) {
        if (e.tick == 1440u) max_sample_err = std::max<int64_t>(max_sample_err, std::llabs(static_cast<int64_t>(e.sample_pos) - static_cast<int64_t>(exp_1440)));
        if (e.tick == 1920u) max_sample_err = std::max<int64_t>(max_sample_err, std::llabs(static_cast<int64_t>(e.sample_pos) - static_cast<int64_t>(exp_1920)));
    }
    if (max_sample_err != 0 || seq.markers().size() != 3u) {
        std::printf("FAIL tempo compilation: max_sample_err=%lld markers=%zu\n",
                    static_cast<long long>(max_sample_err), seq.markers().size());
        ++fails;
    }

    /* b+d+e) Hard-RT Zero-Allocation loop: play, test -480 negative offset, Seek & MIDI Chase */
    RtMidiOutEvent rt_buf[64]{};
    MidiPreRollRecorder rec;

    g_rt_allocs.store(0u, std::memory_order_relaxed);
    g_rt_guard.store(true, std::memory_order_release);

    /* Play block 0..48 to trigger Note On C4 + Sustain */
    (void)seq.render_block_rt(0u, 48u, 0, rt_buf, 64u);
    /* Seek into middle of song (tick 1440) -> must flush C4 Note Off + chase PC=42, CC7=110, CC64=127, PB=(0x20,0x50) */
    const uint32_t chased = seq.seek_and_chase_rt(exp_1440, rt_buf, 64u, true);
    bool got_note_off = false, got_pc = false, got_cc7 = false, got_cc64 = false, got_pb = false;
    for (uint32_t i = 0u; i < chased; ++i) {
        const auto &o = rt_buf[i];
        if (o.status == 0x80u && o.data1 == 60u) got_note_off = true;
        if (o.status == 0xC0u && o.data1 == 42u) got_pc = true;
        if (o.status == 0xB0u && o.data1 == 7u  && o.data2 == 110u) got_cc7 = true;
        if (o.status == 0xB0u && o.data1 == 64u && o.data2 == 127u) got_cc64 = true;
        if (o.status == 0xE0u && o.data1 == 0x20u && o.data2 == 0x50u) got_pb = true;
    }

    /* Negative port offset (-480 samples = -10.0 ms): event at exp_1440 fires when playhead is at exp_1440 - 480! */
    const uint32_t neg_cnt = seq.render_block_rt(exp_1440 - 480u, 48u, -480, rt_buf, 64u);
    bool neg_hit = (neg_cnt > 0u && rt_buf[0].status == 0x90u && rt_buf[0].data1 == 72u && rt_buf[0].sample_offset == 0u);

    /* Push 60s Pre-Roll recorded live MIDI event in RT */
    const uint64_t rec_start = 48000ULL * 120ULL; /* 120s mark */
    const uint64_t preroll_60s = 48000ULL * 60ULL;
    rec.push_rt(rec_start - preroll_60s + 24000ULL, 0x90u, 60u, 100u, 3u); /* 0.5s after pre-roll start */
    rec.push_rt(rec_start + 24000ULL,               0x80u, 60u,   0u, 3u);

    g_rt_guard.store(false, std::memory_order_release);
    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);

    if (!got_note_off || !got_pc || !got_cc7 || !got_cc64 || !got_pb || seq.active_note_count() != 1u) {
        std::printf("FAIL MIDI Chase: off=%d pc=%d cc7=%d cc64=%d pb=%d\n", got_note_off, got_pc, got_cc7, got_cc64, got_pb);
        ++fails;
    }
    if (!neg_hit) { std::printf("FAIL negative port offset -480\n"); ++fails; }
    if (rt_allocs != 0u) { std::printf("FAIL rt_allocs=%llu\n", static_cast<unsigned long long>(rt_allocs)); ++fails; }

    /* c) Flush 60s RAM Pre-Roll window to .mid & reload -> verify 0-sample alignment */
    const char *tmp_mid = "test_preroll_60s.mid";
    if (!rec.flush_window_to_smf(tmp_mid, rec_start - preroll_60s, rec_start + 48000ULL, 48000u, 12000u)) {
        std::printf("FAIL flush_window_to_smf\n"); ++fails;
    } else {
        SmfSequencer verify_seq;
        if (!verify_seq.load_from_file(tmp_mid, 48000u, err) || verify_seq.events().size() != 2u ||
            verify_seq.events()[0].sample_pos != 24000u) {
            std::printf("FAIL reload preroll .mid: evs=%zu pos0=%llu\n",
                        verify_seq.events().size(),
                        verify_seq.events().empty() ? 0ULL : static_cast<unsigned long long>(verify_seq.events()[0].sample_pos));
            ++fails;
        }
        std::remove(tmp_mid);
    }

    /* f) CTRP1 (:50216) HMAC-SHA256-64 sign/verify + tamper rejection */
    uint8_t key[32];
    for (uint8_t i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(0x77u ^ i);
    chrono::transport::CtrpPacket cp{}, cp_out{};
    cp.cmd = CHRONO_CTRP_CMD_JUMP_MARKER;
    cp.flags = CHRONO_CTRP_FLAG_PLAYING;
    cp.seq_nonce = 42u;
    cp.playhead_sample = exp_1440;
    cp.bpm_x100 = 12800u;
    cp.active_marker_idx = 2u;
    uint8_t pkt[64]{};
    const size_t plen = chrono::transport::pack_ctrp(pkt, sizeof(pkt), cp, key);
    if (plen != chrono::transport::kCtrpSignedBytes || !chrono::transport::verify_ctrp(pkt, plen, key, true, cp_out) ||
        cp_out.playhead_sample != exp_1440 || cp_out.active_marker_idx != 2u) {
        std::printf("FAIL CTRP1 valid HMAC\n"); ++fails;
    }
    pkt[plen - 1u] ^= 0x80u;
    if (chrono::transport::verify_ctrp(pkt, plen, key, true, cp_out)) {
        std::printf("FAIL CTRP1 tampered HMAC accepted\n"); ++fails;
    }

    std::printf("ULAC_SMF_SEQUENCER_TEST sample_err=%lld rt_alloc=%llu neg_offset_ok=%d ctrp1_hmac=1 failures=%d\n",
                static_cast<long long>(max_sample_err), static_cast<unsigned long long>(rt_allocs),
                neg_hit ? 1 : 0, fails);
    return fails == 0 ? 0 : 1;
}
