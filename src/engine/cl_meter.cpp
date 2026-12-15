#include "cl_meter.hpp"

#include <cmath>
#include <cstring>

namespace crosslink {
namespace {

constexpr int kSteps = 1201; /* 0.0 .. -120.0 dB in 0.1 dB */

/* thresholds[i] = amplitude of -i/10 dBFS (descending); built once at static-init time, not in the audio path */
struct DbLut {
    uint32_t amp[kSteps];
    uint64_t ms[kSteps];
    DbLut() {
        const double fs = 8388607.0;
        for (int i = 0; i < kSteps; ++i) {
            const double a = fs * std::pow(10.0, -static_cast<double>(i) / 200.0);
            amp[i] = static_cast<uint32_t>(a + 0.5);
            ms[i] = static_cast<uint64_t>(a * a + 0.5);
        }
    }
};
const DbLut &lut() {
    static const DbLut l;
    return l;
}

template <typename V>
int16_t search_desc(const V *t, V v) {
    /* smallest i with t[i] <= v (t descending) -> -i/10 dB */
    if (v == 0) return kMeterFloorDb10;
    int lo = 0, hi = kSteps - 1;
    if (v >= t[0]) return 0;
    if (v < t[hi]) return kMeterFloorDb10;
    while (lo < hi) {
        const int mid = (lo + hi) >> 1;
        if (t[mid] <= v) hi = mid; else lo = mid + 1;
    }
    return static_cast<int16_t>(-lo);
}

} /* namespace */

int16_t amp_to_db10(uint32_t amp) { return search_desc(lut().amp, amp); }
int16_t ms_to_db10(uint64_t mean_square) { return search_desc(lut().ms, mean_square); }

void Meter::reset(uint16_t channels) {
    (void)lut();
    ch_ = channels > kMeterCh ? static_cast<uint16_t>(kMeterCh) : channels;
    std::memset(peak_, 0, sizeof(peak_));
    std::memset(sq_, 0, sizeof(sq_));
    std::memset(first_, 0, sizeof(first_));
    std::memset(nonconst_, 0, sizeof(nonconst_));
    std::memset(clip_, 0, sizeof(clip_));
    std::memset(have_, 0, sizeof(have_));
    std::memset(rms_hist_, 0, sizeof(rms_hist_));
    std::memset(hold_age_ms_, 0, sizeof(hold_age_ms_));
    std::memset(silent_age_ms_, 0, sizeof(silent_age_ms_));
    for (auto &h : hold_) h = kMeterFloorDb10;
    n_ = 0u;
    plc_ = 0u;
    rms_idx_ = 0u;
}

void Meter::reset_peaks() {
    for (auto &h : hold_) h = kMeterFloorDb10;
    std::memset(hold_age_ms_, 0, sizeof(hold_age_ms_));
}

void Meter::add_block(const int32_t *planar, uint32_t n, uint32_t stride_ch, bool plc_frame) {
    if (planar == nullptr || n == 0u) return;
    for (uint32_t c = 0u; c < ch_; ++c) {
        const int32_t *x = planar + static_cast<size_t>(c) * stride_ch;
        uint32_t pk = peak_[c];
        uint64_t sq = sq_[c];
        const int32_t f = have_[c] ? first_[c] : x[0];
        uint8_t nc = nonconst_[c];
        for (uint32_t i = 0u; i < n; ++i) {
            const int32_t v = x[i];
            const uint32_t a = static_cast<uint32_t>(v < 0 ? -static_cast<int64_t>(v) : v);
            pk = a > pk ? a : pk;
            sq += static_cast<uint64_t>(static_cast<int64_t>(v) * v);
            nc |= static_cast<uint8_t>(v != f);
        }
        if (pk >= 8388607u) clip_[c] = 1u;
        peak_[c] = pk;
        sq_[c] = sq;
        first_[c] = f;
        have_[c] = 1u;
        nonconst_[c] = nc;
    }
    n_ += n;
    plc_ |= plc_frame ? 1u : 0u;
}

void Meter::publish(MeterSnapshot &out, uint32_t elapsed_ms) {
    out.channels = ch_;
    uint32_t silent = 0u;
    for (uint32_t c = 0u; c < ch_; ++c) {
        const uint64_t ms = n_ > 0u ? sq_[c] / n_ : 0u;
        rms_hist_[c][rms_idx_] = ms;
        uint64_t acc = 0u;
        for (uint32_t k = 0u; k < kRmsWin; ++k) acc += rms_hist_[c][k];
        const int16_t pk = amp_to_db10(peak_[c]);
        const int16_t rms = ms_to_db10(acc / kRmsWin);
        /* hold: 2 s, then falls 20 dB/s */
        if (pk >= hold_[c]) { hold_[c] = pk; hold_age_ms_[c] = 0u; }
        else {
            hold_age_ms_[c] += elapsed_ms;
            if (hold_age_ms_[c] > 2000u) {
                const int32_t fall = static_cast<int32_t>(elapsed_ms) * 2; /* 0.1 dB units: 20 dB/s = 2 per ms */
                hold_[c] = static_cast<int16_t>(hold_[c] - fall < pk ? pk : hold_[c] - fall);
            }
        }
        const bool zero = have_[c] && peak_[c] == 0u;
        silent_age_ms_[c] = zero ? silent_age_ms_[c] + elapsed_ms : 0u;
        uint8_t fl = 0u;
        if (pk > -900) fl |= kFlagSignal;
        if (zero) { fl |= kFlagGatedSilent; ++silent; }
        if (have_[c] && !zero && nonconst_[c] == 0u) fl |= kFlagConstDc;
        if (clip_[c]) fl |= kFlagClip;
        if (plc_) fl |= kFlagPlc;
        out.peak_db10[c] = pk;
        out.hold_db10[c] = hold_[c];
        out.rms_db10[c] = rms;
        out.flags[c] = fl;
        peak_[c] = 0u;
        sq_[c] = 0u;
        nonconst_[c] = 0u;
        clip_[c] = 0u;
        have_[c] = 0u;
    }
    for (uint32_t c = ch_; c < kMeterCh; ++c) {
        out.peak_db10[c] = out.hold_db10[c] = out.rms_db10[c] = kMeterFloorDb10;
        out.flags[c] = 0u;
    }
    out.silent_channels = silent;
    rms_idx_ = (rms_idx_ + 1u) % kRmsWin;
    n_ = 0u;
    plc_ = 0u;
}

} /* namespace crosslink */
