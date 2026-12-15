/*
 * Built-in test signal generator. Every signal is a pure function of (frame index, channel), so the receiver can
 * rebuild the reference of any frame and verify the stream bit for bit:
 *   Silence            digital zero (ULAC-256 codes it at 0 bps)
 *   Sine 1 kHz -18 dBFS on every channel (integer table, built once)
 *   StudioHarmonicMix  the ULAC-256 certification signal (loop of 9600 samples)
 *   Channel-ID Impulse once a second channel c carries one impulse of amplitude (c + 1) * 32767 at sample c % N
 */
#ifndef CROSSLINK_TESTGEN_HPP
#define CROSSLINK_TESTGEN_HPP

#include <cstdint>
#include <vector>

namespace crosslink {

class TestGenerator {
public:
    /* signal: 0 Silence, 1 Sine1k, 2 StudioHarmonicMix, 3 ChannelIdImpulse */
    void configure(uint8_t signal, uint16_t channels, uint16_t frame_size, uint32_t sample_rate);
    /* planar channels x frame_size */
    void frame(uint64_t index, int32_t *out) const;
    uint8_t signal() const { return signal_; }
    static uint64_t hash(const int32_t *p, size_t n);

private:
    uint8_t  signal_ = 0u;
    uint16_t ch_ = 0u, n_ = 48u;
    uint32_t rate_ = 48000u;
    std::vector<int32_t> sine_;               /* one period */
    std::vector<std::vector<int32_t>> loop_;  /* StudioHarmonicMix */
};

} /* namespace crosslink */
#endif
