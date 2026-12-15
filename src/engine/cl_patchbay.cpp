#include "cl_patchbay.hpp"

#include <cstring>

namespace crosslink {

void Patchbay::publish() {
    ++edit_.revision;
    live_.store(edit_);
}

void Patchbay::identity(uint32_t n) {
    std::lock_guard<std::mutex> g(m_);
    for (uint32_t d = 0u; d < kPatchCh; ++d) edit_.src[d] = static_cast<int16_t>(d < n ? static_cast<int>(d) : -1);
    publish();
}

void Patchbay::clear() {
    std::lock_guard<std::mutex> g(m_);
    for (auto &s : edit_.src) s = -1;
    publish();
}

void Patchbay::set(uint32_t dst, int src) {
    if (dst >= kPatchCh) return;
    std::lock_guard<std::mutex> g(m_);
    edit_.src[dst] = static_cast<int16_t>(src >= 0 && src < static_cast<int>(kPatchCh) ? src : -1);
    publish();
}

void Patchbay::route_block(uint32_t dst0, uint32_t src0, uint32_t len) {
    std::lock_guard<std::mutex> g(m_);
    for (uint32_t i = 0u; i < len; ++i) {
        const uint32_t d = dst0 + i, s = src0 + i;
        if (d >= kPatchCh) break;
        edit_.src[d] = static_cast<int16_t>(s < kPatchCh ? static_cast<int>(s) : -1);
    }
    publish();
}

static void set_bit(uint64_t *w, uint32_t d, bool on) {
    const uint64_t b = 1ULL << (d & 63u);
    if (on) w[d >> 6] |= b; else w[d >> 6] &= ~b;
}

void Patchbay::set_mute(uint32_t dst, bool on) {
    if (dst >= kPatchCh) return;
    std::lock_guard<std::mutex> g(m_);
    set_bit(edit_.mute, dst, on);
    publish();
}

void Patchbay::set_solo(uint32_t dst, bool on) {
    if (dst >= kPatchCh) return;
    std::lock_guard<std::mutex> g(m_);
    set_bit(edit_.solo, dst, on);
    publish();
}

void Patchbay::toggle_mute(uint32_t dst) {
    if (dst >= kPatchCh) return;
    std::lock_guard<std::mutex> g(m_);
    set_bit(edit_.mute, dst, !edit_.muted(dst));
    publish();
}

void Patchbay::toggle_solo(uint32_t dst) {
    if (dst >= kPatchCh) return;
    std::lock_guard<std::mutex> g(m_);
    set_bit(edit_.solo, dst, !edit_.soloed(dst));
    publish();
}

void Patchbay::set_bank_mute(uint32_t dst0, uint32_t len, bool on) {
    std::lock_guard<std::mutex> g(m_);
    for (uint32_t i = 0u; i < len && dst0 + i < kPatchCh; ++i) set_bit(edit_.mute, dst0 + i, on);
    publish();
}

void Patchbay::set_bank_solo(uint32_t dst0, uint32_t len, bool on) {
    std::lock_guard<std::mutex> g(m_);
    for (uint32_t i = 0u; i < len && dst0 + i < kPatchCh; ++i) set_bit(edit_.solo, dst0 + i, on);
    publish();
}

void Patchbay::clear_mute_solo() {
    std::lock_guard<std::mutex> g(m_);
    std::memset(edit_.mute, 0, sizeof(edit_.mute));
    std::memset(edit_.solo, 0, sizeof(edit_.solo));
    publish();
}

PatchMap Patchbay::snapshot() const {
    PatchMap m{};
    if (!live_.load(m)) {
        std::lock_guard<std::mutex> g(m_);
        m = edit_;
    }
    return m;
}

void Patchbay::load(const PatchMap &m) {
    std::lock_guard<std::mutex> g(m_);
    const uint32_t r = edit_.revision;
    edit_ = m;
    edit_.revision = r;
    publish();
}

uint32_t Patchbay::revision() const {
    std::lock_guard<std::mutex> g(m_);
    return edit_.revision;
}

void Patchbay::apply(const PatchMap &m, const int32_t *in, uint32_t in_ch, int32_t *out, uint32_t out_ch, uint32_t n, uint32_t stride) {
    const bool solo = m.any_solo();
    for (uint32_t d = 0u; d < out_ch; ++d) {
        int32_t *o = out + static_cast<size_t>(d) * stride;
        const int s = (d < kPatchCh) ? ((solo ? !m.soloed(d) : m.muted(d)) ? -1 : m.src[d]) : -1;
        if (s < 0 || static_cast<uint32_t>(s) >= in_ch || in == nullptr) { std::memset(o, 0, n * sizeof(int32_t)); continue; }
        std::memcpy(o, in + static_cast<size_t>(s) * stride, n * sizeof(int32_t));
    }
}

} /* namespace crosslink */
