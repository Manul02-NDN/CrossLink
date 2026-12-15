/*
 * Fixed-point 256-channel meter: Peak, Peak-Hold (2 s, then 20 dB/s fall) and RMS over a 300 ms window, in 0.1 dB
 * steps from a threshold LUT (built once, outside the audio path; no log10f in real time), plus per-channel flags.
 * Input is 24-bit audio in int32 (the ULAC-256 sample format).
 */
#ifndef CROSSLINK_METER_HPP
#define CROSSLINK_METER_HPP

#include <cstdint>

namespace crosslink {

constexpr uint32_t kMeterCh = 256u;
constexpr int16_t  kMeterFloorDb10 = -1200; /* -120.0 dBFS */

enum MeterFlag : uint8_t {
    kFlagSignal      = 0x01, /* above -90 dBFS */
    kFlagGatedSilent = 0x02, /* digital zero for the whole window: ULAC-256 codes it at 0 bps */
    kFlagConstDc     = 0x04, /* constant non-zero value (coded as one 24-bit constant) */
    kFlagClip        = 0x08, /* a sample reached +/- full scale */
    kFlagPlc         = 0x10  /* concealed audio in the window (RX) */
};

struct MeterSnapshot {
    uint32_t seq = 0u;
    uint16_t channels = 0u;
    uint16_t pad = 0u;
    int16_t  peak_db10[kMeterCh];
    int16_t  hold_db10[kMeterCh];
    int16_t  rms_db10[kMeterCh];
    uint8_t  flags[kMeterCh];
    uint32_t silent_channels = 0u; /* channels currently gated at 0 bps */
};

/* dB (x10) of an amplitude relative to full scale 2^23 - 1, by LUT */
int16_t amp_to_db10(uint32_t amp);
/* dB (x10) of a mean square (amplitude^2) */
int16_t ms_to_db10(uint64_t mean_square);

class Meter {
public:
    void reset(uint16_t channels);
    /* accumulates one planar block of n frames (called from the engine threads) */
    void add_block(const int32_t *planar, uint32_t n, uint32_t stride_ch, bool plc_frame);
    /* closes a 1/60 s window: fills out (peak, hold, rms, flags); elapsed_ms drives the hold / fall timers */
    void publish(MeterSnapshot &out, uint32_t elapsed_ms);
    void reset_peaks();
    uint16_t channels() const { return ch_; }

private:
    uint16_t ch_ = 0u;
    uint32_t peak_[kMeterCh] = {};
    uint64_t sq_[kMeterCh] = {};
    int32_t  first_[kMeterCh] = {};
    uint8_t  nonconst_[kMeterCh] = {};
    uint8_t  clip_[kMeterCh] = {};
    uint8_t  have_[kMeterCh] = {};
    uint32_t n_ = 0u;
    uint8_t  plc_ = 0u;
    /* RMS window: 300 ms of mean squares in 1/60 s steps (18 windows) */
    static constexpr uint32_t kRmsWin = 18u;
    uint64_t rms_hist_[kMeterCh][kRmsWin] = {};
    uint32_t rms_idx_ = 0u;
    int16_t  hold_[kMeterCh] = {};
    uint32_t hold_age_ms_[kMeterCh] = {};
    uint32_t silent_age_ms_[kMeterCh] = {};
};

} /* namespace crosslink */
#endif
