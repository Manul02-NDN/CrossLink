/*
 * 256 x 256 bank patchbay: every destination channel takes one source channel (or nothing), with per-channel Mute
 * and Solo. Edits happen on the UI thread under a mutex; the engine threads read a SeqLock snapshot once per frame.
 */
#ifndef CROSSLINK_PATCHBAY_HPP
#define CROSSLINK_PATCHBAY_HPP

#include "cl_seqlock.hpp"

#include <cstdint>
#include <mutex>

namespace crosslink {

constexpr uint32_t kPatchCh = 256u;

struct PatchMap {
    int16_t  src[kPatchCh];        /* source channel of each destination, -1 = unpatched */
    uint64_t mute[kPatchCh / 64u];
    uint64_t solo[kPatchCh / 64u];
    uint32_t revision;

    bool muted(uint32_t d) const { return ((mute[d >> 6] >> (d & 63u)) & 1u) != 0u; }
    bool soloed(uint32_t d) const { return ((solo[d >> 6] >> (d & 63u)) & 1u) != 0u; }
    bool any_solo() const { return (solo[0] | solo[1] | solo[2] | solo[3]) != 0u; }
    /* the source a destination plays (-1 = silence) after mute / solo */
    int source_of(uint32_t d) const {
        if (d >= kPatchCh) return -1;
        if (any_solo() ? !soloed(d) : muted(d)) return -1;
        return src[d];
    }
};

class Patchbay {
public:
    Patchbay() { identity(kPatchCh); }

    void identity(uint32_t n);
    void clear();
    void set(uint32_t dst, int src);
    /* routes a block: dst0..dst0+len-1 <- src0..src0+len-1 (len 8 / 16 / 32 or any) */
    void route_block(uint32_t dst0, uint32_t src0, uint32_t len);
    void set_mute(uint32_t dst, bool on);
    void set_solo(uint32_t dst, bool on);
    void toggle_mute(uint32_t dst);
    void toggle_solo(uint32_t dst);
    void set_bank_mute(uint32_t dst0, uint32_t len, bool on);
    void set_bank_solo(uint32_t dst0, uint32_t len, bool on);
    void clear_mute_solo();

    PatchMap snapshot() const;            /* engine threads */
    void     load(const PatchMap &m);     /* presets */
    uint32_t revision() const;

    /*
     * Applies the map to one frame: out (dst planar, out_ch lanes) <- in (src planar, in_ch lanes), n samples each.
     * Lanes are `stride` samples apart.
     */
    static void apply(const PatchMap &m, const int32_t *in, uint32_t in_ch, int32_t *out, uint32_t out_ch, uint32_t n, uint32_t stride);

private:
    void publish();
    mutable std::mutex m_;
    PatchMap           edit_{};
    SeqLock<PatchMap>  live_;
};

} /* namespace crosslink */
#endif
