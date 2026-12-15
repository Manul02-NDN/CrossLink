#include "cl_testgen.hpp"

#include "test_signals.hpp"

#include <cmath>
#include <cstring>

namespace crosslink {

void TestGenerator::configure(uint8_t signal, uint16_t channels, uint16_t frame_size, uint32_t sample_rate) {
    signal_ = signal;
    ch_ = channels;
    n_ = frame_size;
    rate_ = sample_rate;
    sine_.clear();
    loop_.clear();
    if (signal == 1u) {
        const uint32_t period = rate_ / 1000u; /* 48 or 96 samples: exactly 1 kHz */
        const double amp = 8388607.0 * std::pow(10.0, -18.0 / 20.0);
        sine_.resize(period);
        for (uint32_t i = 0u; i < period; ++i)
            sine_[i] = static_cast<int32_t>(std::lround(amp * std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(i) / period)));
    } else if (signal == 2u) {
        const uint32_t lf = 9600u / n_;
        loop_.resize(lf);
        for (uint32_t f = 0u; f < lf; ++f) loop_[f] = ulac::test::generate_signal(ulac::test::SignalType::StudioHarmonicMix, ch_, n_, 24u, f);
    }
}

void TestGenerator::frame(uint64_t index, int32_t *out) const {
    const size_t total = static_cast<size_t>(ch_) * n_;
    switch (signal_) {
    case 1u: {
        const uint32_t period = static_cast<uint32_t>(sine_.size());
        const uint64_t s0 = index * n_;
        for (uint32_t i = 0u; i < n_; ++i) out[i] = sine_[static_cast<size_t>((s0 + i) % period)];
        for (uint16_t c = 1u; c < ch_; ++c) std::memcpy(out + static_cast<size_t>(c) * n_, out, n_ * sizeof(int32_t));
        break;
    }
    case 2u:
        std::memcpy(out, loop_[static_cast<size_t>(index % loop_.size())].data(), total * sizeof(int32_t));
        break;
    case 3u: {
        std::memset(out, 0, total * sizeof(int32_t));
        const uint64_t frames_per_s = rate_ / n_;
        if (index % frames_per_s == 0u) {
            for (uint16_t c = 0u; c < ch_; ++c) {
                const int64_t a = static_cast<int64_t>(c + 1u) * 32767;
                out[static_cast<size_t>(c) * n_ + (c % n_)] = static_cast<int32_t>(a > 8388607 ? 8388607 : a);
            }
        }
        break;
    }
    default:
        std::memset(out, 0, total * sizeof(int32_t));
        break;
    }
}

uint64_t TestGenerator::hash(const int32_t *p, size_t n) {
    uint64_t x = 1469598103934665603ULL;
    for (size_t k = 0u; k < n; ++k) {
        x ^= static_cast<uint32_t>(p[k]);
        x *= 0x100000001B3ULL;
    }
    return x;
}

} /* namespace crosslink */
