#include "cl_multi_device.hpp"
#include "lanvid/lv_diag_flight_recorder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#elif defined(__APPLE__)
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#elif defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>
#endif

namespace crosslink {

namespace {

inline int32_t clamp24(int64_t v) noexcept {
    constexpr int64_t kMax =  8388607LL;
    constexpr int64_t kMin = -8388608LL;
    if (v > kMax) return static_cast<int32_t>(kMax);
    if (v < kMin) return static_cast<int32_t>(kMin);
    return static_cast<int32_t>(v);
}

inline int32_t gain_q16_from_db_x10(int16_t db_x10) noexcept {
    if (db_x10 == 0) return 65536;
    if (db_x10 <= -600) return 0;
    const double db = static_cast<double>(db_x10) * 0.1;
    const double lin = std::pow(10.0, db / 20.0);
    return static_cast<int32_t>(lin * 65536.0 + 0.5);
}

} /* namespace */

/* ============================ LocalPatchbay ============================ */

LocalPatchbay::LocalPatchbay() {
    clear();
}

void LocalPatchbay::publish_locked() {
    edit_.active_tx_mask[0] = edit_.active_tx_mask[1] = 0u;
    edit_.active_tx_mask[2] = edit_.active_tx_mask[3] = 0u;
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        const auto &r = edit_.routes[i];
        if ((r.flags & CHRONO_ROUTE_FLAG_ACTIVE) && !(r.flags & CHRONO_ROUTE_FLAG_MUTE)) {
            if (r.dst_dev_id == kDevIdLanTrunk && r.dst_ch < 256u) {
                edit_.active_tx_mask[r.dst_ch >> 6] |= (1ULL << (r.dst_ch & 63u));
            }
        }
    }
    ++edit_.revision;
    live_.store(edit_);
    LV_DIAG_COUNTER_INC(LV_DIAG_CTR_MATRIX_SWAPS);
}

void LocalPatchbay::clear() {
    std::lock_guard<std::mutex> lk(m_);
    edit_.count = 0u;
    publish_locked();
}

bool LocalPatchbay::would_create_feedback_loop_locked(const LocalRouteEntry &r) const noexcept {
    if (r.src_dev_id == kDevIdLanTrunk || r.dst_dev_id == kDevIdLanTrunk) return false;
    /* Direct self-loop: always block exact-channel self-loop and physical hardware duplex self-loop (slot >= 3) */
    if (r.src_dev_id == r.dst_dev_id && (r.src_dev_id >= 3u || r.src_ch == r.dst_ch)) return true;
    /* 2-hop cycle detection: existing dst_dev -> src_dev */
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        const auto &e = edit_.routes[i];
        if ((e.flags & CHRONO_ROUTE_FLAG_ACTIVE) && !(e.flags & CHRONO_ROUTE_FLAG_MUTE)) {
            if (e.src_dev_id == r.dst_dev_id && e.dst_dev_id == r.src_dev_id) return true;
        }
    }
    return false;
}

bool LocalPatchbay::add_route(const LocalRouteEntry &r, bool force_override) {
    std::lock_guard<std::mutex> lk(m_);
    if (!force_override && loop_guard_.load(std::memory_order_acquire) && would_create_feedback_loop_locked(r)) {
        LV_DIAG_RECORD(r.src_dev_id, LV_DIAG_DOM_MATRIX, LV_DIAG_EVT_LOOP_GUARD, r.src_ch, r.dst_ch);
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_LOOP_GUARD_TRIPS);
        return false;
    }
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        auto &e = edit_.routes[i];
        if (e.src_dev_id == r.src_dev_id && e.src_ch == r.src_ch &&
            e.dst_dev_id == r.dst_dev_id && e.dst_ch == r.dst_ch) {
            e = r;
            publish_locked();
            return true;
        }
    }
    if (edit_.count >= kMaxLocalPatchRoutes) return false;
    edit_.routes[edit_.count++] = r;
    publish_locked();
    return true;
}

void LocalPatchbay::paint_diagonal(uint8_t src_dev, uint16_t src_ch0, uint8_t dst_dev, uint16_t dst_ch0,
                                   uint16_t count, bool erase, bool force_override) {
    for (uint16_t k = 0u; k < count; ++k) {
        const uint16_t sc = static_cast<uint16_t>(src_ch0 + k);
        const uint16_t dc = static_cast<uint16_t>(dst_ch0 + k);
        if (erase) (void)remove_route(src_dev, sc, dst_dev, dc);
        else {
            LocalRouteEntry r{};
            r.src_dev_id = src_dev; r.src_ch = sc;
            r.dst_dev_id = dst_dev; r.dst_ch = dc;
            r.gain_db_x10 = 0; r.flags = CHRONO_ROUTE_FLAG_ACTIVE;
            (void)add_route(r, force_override);
        }
    }
}

bool LocalPatchbay::set_route_trim(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch, int16_t gain_db_x10) {
    std::lock_guard<std::mutex> lk(m_);
    const int16_t clamped = std::clamp<int16_t>(gain_db_x10, -600, 120);
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        auto &e = edit_.routes[i];
        if (e.src_dev_id == src_dev && e.src_ch == src_ch && e.dst_dev_id == dst_dev && e.dst_ch == dst_ch) {
            e.gain_db_x10 = clamped;
            publish_locked();
            return true;
        }
    }
    return false;
}

bool LocalPatchbay::toggle_route_phase(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch) {
    std::lock_guard<std::mutex> lk(m_);
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        auto &e = edit_.routes[i];
        if (e.src_dev_id == src_dev && e.src_ch == src_ch && e.dst_dev_id == dst_dev && e.dst_ch == dst_ch) {
            e.flags ^= CHRONO_ROUTE_FLAG_PHASE_INV;
            publish_locked();
            return true;
        }
    }
    return false;
}

void LocalPatchbay::set_pfl_solo(bool active, uint8_t src_dev, uint16_t src_ch, uint8_t monitor_dev) {
    std::lock_guard<std::mutex> lk(m_);
    edit_.pfl_active  = active ? 1u : 0u;
    edit_.pfl_src_dev = src_dev;
    edit_.pfl_src_ch  = src_ch;
    edit_.pfl_mon_dev = monitor_dev;
    publish_locked();
}

void LocalPatchbay::clear_pfl_solo() {
    std::lock_guard<std::mutex> lk(m_);
    edit_.pfl_active = 0u;
    publish_locked();
}

void LocalPatchbay::set_loop_guard(bool enabled) noexcept { loop_guard_.store(enabled, std::memory_order_release); }
bool LocalPatchbay::loop_guard_enabled() const noexcept { return loop_guard_.load(std::memory_order_acquire); }

bool LocalPatchbay::save_quick_scene(uint8_t slot_idx) {
    if (slot_idx >= 4u) return false;
    std::lock_guard<std::mutex> lk(m_);
    quick_scenes_[slot_idx] = edit_;
    quick_scene_valid_[slot_idx] = true;
    return true;
}

bool LocalPatchbay::recall_quick_scene(uint8_t slot_idx) {
    if (slot_idx >= 4u) return false;
    std::lock_guard<std::mutex> lk(m_);
    if (!quick_scene_valid_[slot_idx]) return false;
    const uint32_t rev = edit_.revision;
    edit_ = quick_scenes_[slot_idx];
    edit_.revision = rev;
    publish_locked();
    return true;
}

bool LocalPatchbay::quick_scene_occupied(uint8_t slot_idx) const {
    if (slot_idx >= 4u) return false;
    std::lock_guard<std::mutex> lk(m_);
    return quick_scene_valid_[slot_idx];
}

void LocalPatchbay::set_channel_label(uint8_t dev_id, uint16_t ch, const std::string &lbl) {
    std::lock_guard<std::mutex> lk(m_);
    const size_t idx = (static_cast<size_t>(dev_id & 7u) * 256u) + (ch & 255u);
    if (idx < ch_labels_.size()) ch_labels_[idx] = lbl.substr(0u, 23u);
}

std::string LocalPatchbay::get_channel_label(uint8_t dev_id, uint16_t ch) const {
    std::lock_guard<std::mutex> lk(m_);
    const size_t idx = (static_cast<size_t>(dev_id & 7u) * 256u) + (ch & 255u);
    return idx < ch_labels_.size() ? ch_labels_[idx] : std::string();
}

bool LocalPatchbay::remove_route(uint8_t src_dev, uint16_t src_ch, uint8_t dst_dev, uint16_t dst_ch) {
    std::lock_guard<std::mutex> lk(m_);
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        const auto &e = edit_.routes[i];
        if (e.src_dev_id == src_dev && e.src_ch == src_ch &&
            e.dst_dev_id == dst_dev && e.dst_ch == dst_ch) {
            edit_.routes[i] = edit_.routes[edit_.count - 1u];
            --edit_.count;
            publish_locked();
            return true;
        }
    }
    return false;
}

void LocalPatchbay::set_monitor_pair(uint8_t src_dev, uint16_t src_ch_l, uint16_t src_ch_r, uint8_t primary_out_dev) {
    std::lock_guard<std::mutex> lk(m_);
    /* Replace existing routes feeding primary_out_dev ch 0 & 1 */
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < edit_.count; ++i) {
        const auto &e = edit_.routes[i];
        if (e.dst_dev_id == primary_out_dev && (e.dst_ch == 0u || e.dst_ch == 1u)) continue;
        edit_.routes[w++] = e;
    }
    edit_.count = w;
    if (edit_.count + 2u <= kMaxLocalPatchRoutes) {
        LocalRouteEntry rl{};
        rl.src_dev_id = src_dev; rl.src_ch = src_ch_l;
        rl.dst_dev_id = primary_out_dev; rl.dst_ch = 0u;
        rl.gain_db_x10 = 0; rl.flags = CHRONO_ROUTE_FLAG_ACTIVE;
        std::snprintf(rl.label, sizeof(rl.label), "Monitor L");
        edit_.routes[edit_.count++] = rl;

        LocalRouteEntry rr{};
        rr.src_dev_id = src_dev; rr.src_ch = src_ch_r;
        rr.dst_dev_id = primary_out_dev; rr.dst_ch = 1u;
        rr.gain_db_x10 = 0; rr.flags = CHRONO_ROUTE_FLAG_ACTIVE;
        std::snprintf(rr.label, sizeof(rr.label), "Monitor R");
        edit_.routes[edit_.count++] = rr;
    }
    publish_locked();
}

void LocalPatchbay::set_identity_trunk(uint8_t dev_id, uint16_t ch_count) {
    std::lock_guard<std::mutex> lk(m_);
    edit_.count = 0u;
    const uint16_t n = std::min<uint16_t>(ch_count, static_cast<uint16_t>(kMaxLocalPatchRoutes / 2u));
    for (uint16_t c = 0u; c < n; ++c) {
        LocalRouteEntry tx{};
        tx.src_dev_id = dev_id; tx.src_ch = c;
        tx.dst_dev_id = kDevIdLanTrunk; tx.dst_ch = c;
        tx.gain_db_x10 = 0; tx.flags = CHRONO_ROUTE_FLAG_ACTIVE;
        edit_.routes[edit_.count++] = tx;

        LocalRouteEntry rx{};
        rx.src_dev_id = kDevIdLanTrunk; rx.src_ch = c;
        rx.dst_dev_id = dev_id; rx.dst_ch = c;
        rx.gain_db_x10 = 0; rx.flags = CHRONO_ROUTE_FLAG_ACTIVE;
        edit_.routes[edit_.count++] = rx;
    }
    publish_locked();
}

LocalPatchSnapshot LocalPatchbay::snapshot() const noexcept {
    LocalPatchSnapshot s{};
    (void)live_.load(s);
    return s;
}

uint32_t LocalPatchbay::revision() const noexcept {
    LocalPatchSnapshot s{};
    (void)live_.load(s);
    return s.revision;
}

void LocalPatchbay::apply_rt(const LocalPatchSnapshot &snap,
                             const int32_t *const *in_ptrs, const uint16_t *in_ch,
                             int32_t *const *out_ptrs, const uint16_t *out_ch,
                             uint32_t slot_count,
                             const int32_t *lan_rx, uint16_t lan_rx_ch,
                             int32_t *lan_tx, uint16_t lan_tx_ch,
                             uint32_t frames, uint32_t stride) noexcept {
    /* Zero outputs before sparse accumulation */
    for (uint32_t s = 0u; s < slot_count; ++s) {
        if (out_ptrs && out_ptrs[s] && out_ch && out_ch[s] > 0u) {
            for (uint16_t c = 0u; c < out_ch[s]; ++c) {
                std::memset(out_ptrs[s] + static_cast<size_t>(c) * stride, 0, frames * sizeof(int32_t));
            }
        }
    }
    if (lan_tx && lan_tx_ch > 0u) {
        for (uint16_t c = 0u; c < lan_tx_ch; ++c) {
            std::memset(lan_tx + static_cast<size_t>(c) * stride, 0, frames * sizeof(int32_t));
        }
    }

    /* Track first-writer per destination for bit-exact unity fast path (full 256 channels per slot) */
    uint8_t slot_written[kMaxLocalSlots][256]{};
    uint8_t lan_written[256]{};

    const uint32_t rcnt = std::min<uint32_t>(snap.count, kMaxLocalPatchRoutes);
    for (uint32_t i = 0u; i < rcnt; ++i) {
        const auto &r = snap.routes[i];
        if (!(r.flags & CHRONO_ROUTE_FLAG_ACTIVE) || (r.flags & CHRONO_ROUTE_FLAG_MUTE)) continue;

        const int32_t *src = nullptr;
        if (r.src_dev_id == kDevIdLanTrunk) {
            if (lan_rx && r.src_ch < lan_rx_ch) src = lan_rx + static_cast<size_t>(r.src_ch) * stride;
        } else if (r.src_dev_id < slot_count && in_ptrs && in_ptrs[r.src_dev_id] && in_ch && r.src_ch < in_ch[r.src_dev_id]) {
            src = in_ptrs[r.src_dev_id] + static_cast<size_t>(r.src_ch) * stride;
        }
        if (!src) continue;

        int32_t *dst = nullptr;
        uint8_t *wflag = nullptr;
        if (r.dst_dev_id == kDevIdLanTrunk) {
            if (lan_tx && r.dst_ch < lan_tx_ch) {
                dst = lan_tx + static_cast<size_t>(r.dst_ch) * stride;
                if (r.dst_ch < 256u) wflag = &lan_written[r.dst_ch];
            }
        } else if (r.dst_dev_id < slot_count && out_ptrs && out_ptrs[r.dst_dev_id] && out_ch && r.dst_ch < out_ch[r.dst_dev_id]) {
            dst = out_ptrs[r.dst_dev_id] + static_cast<size_t>(r.dst_ch) * stride;
            if (r.dst_dev_id < kMaxLocalSlots && r.dst_ch < 256u) wflag = &slot_written[r.dst_dev_id][r.dst_ch];
        }
        if (!dst) continue;

        const bool inv = (r.flags & CHRONO_ROUTE_FLAG_PHASE_INV) != 0u;
        const bool is_unity = (r.gain_db_x10 == 0 && !inv);
        const bool first = (wflag != nullptr && *wflag == 0u);
        if (wflag) *wflag = 1u;

        if (is_unity && first) {
            /* 100% bit-exact copy (max_err == 0) */
            std::memcpy(dst, src, frames * sizeof(int32_t));
        } else if (is_unity) {
            for (uint32_t f = 0u; f < frames; ++f) {
                dst[f] = clamp24(static_cast<int64_t>(dst[f]) + static_cast<int64_t>(src[f]));
            }
        } else {
            const int64_t gq16 = static_cast<int64_t>(gain_q16_from_db_x10(r.gain_db_x10)) * (inv ? -1LL : 1LL);
            for (uint32_t f = 0u; f < frames; ++f) {
                const int64_t scaled = (static_cast<int64_t>(src[f]) * gq16) >> 16;
                dst[f] = clamp24(static_cast<int64_t>(dst[f]) + scaled);
            }
        }
    }

    /* Non-destructive PFL Solo Bus: overrides ONLY monitor stereo pair (ch 0..1 of pfl_mon_dev)
       leaving ASIO / BroadcastDAW / OBS Tap / LAN Trunk 100% untouched & bit-exact! */
    if (snap.pfl_active != 0u && snap.pfl_mon_dev < slot_count && out_ptrs && out_ptrs[snap.pfl_mon_dev] &&
        out_ch && out_ch[snap.pfl_mon_dev] >= 2u) {
        const int32_t *psrc = nullptr;
        if (snap.pfl_src_dev == kDevIdLanTrunk) {
            if (lan_rx && snap.pfl_src_ch < lan_rx_ch) psrc = lan_rx + static_cast<size_t>(snap.pfl_src_ch) * stride;
        } else if (snap.pfl_src_dev < slot_count && in_ptrs && in_ptrs[snap.pfl_src_dev] &&
                   in_ch && snap.pfl_src_ch < in_ch[snap.pfl_src_dev]) {
            psrc = in_ptrs[snap.pfl_src_dev] + static_cast<size_t>(snap.pfl_src_ch) * stride;
        }
        if (psrc) {
            std::memcpy(out_ptrs[snap.pfl_mon_dev], psrc, frames * sizeof(int32_t));
            std::memcpy(out_ptrs[snap.pfl_mon_dev] + stride, psrc, frames * sizeof(int32_t));
        }
    }
}

/* ============================ MultiDeviceRack ============================ */

MultiDeviceRack::MultiDeviceRack() {
    /* Slots 0..2 are the permanent 3 virtual SHM buses */
    slots_[0].desc = { 0u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualSystemShm),    256u, 256u, true,  true,  false, true,  0.0, -120.0f, "CrossLink_Virtual_System (ASIO/HAL)", "shm-v2.1" };
    slots_[1].desc = { 1u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualDawDirect),    256u, 256u, true,  true,  false, false, 0.0, -120.0f, "CrossLink_DAW_Direct (BroadcastDAW)", "shm-v2.1" };
    slots_[2].desc = { 2u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualBroadcastTap),   0u, 256u, true,  true,  false, false, 0.0, -120.0f, "CrossLink_Broadcast_Tap (OBS Studio)", "shm-spmc" };
    slots_[3].desc = { 3u, static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalWasapi),        2u,   2u, false, false, true,  false, 0.0, -120.0f, "System default", "" };
}

MultiDeviceRack::~MultiDeviceRack() {
    for (uint8_t s = 0u; s < kMaxLocalSlots; ++s) detach_slot(s);
}

std::vector<LocalDeviceDesc> MultiDeviceRack::enumerate_audio_devices() {
    std::vector<LocalDeviceDesc> out;
    out.push_back({ 0u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualSystemShm),    256u, 256u, true, true,  false, true,  0.0, -120.0f, "CrossLink_Virtual_System (ASIO/HAL)", "shm-v2.1" });
    out.push_back({ 1u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualDawDirect),    256u, 256u, true, true,  false, false, 0.0, -120.0f, "CrossLink_DAW_Direct (BroadcastDAW)", "shm-v2.1" });
    out.push_back({ 2u, static_cast<uint8_t>(chrono::fabric::DeviceKind::VirtualBroadcastTap),   0u, 256u, true, true,  false, false, 0.0, -120.0f, "CrossLink_Broadcast_Tap (OBS Studio)", "shm-spmc" });

    uint8_t id = 3u;
#if defined(_WIN32)
    /* Safe non-RT Windows audio inventory: IMMDeviceEnumerator (Render + Capture + real channel counts)
       + read-only HKLM\SOFTWARE\ASIO scan (never opens exclusive ASIO drivers held by Reaper/Fireface!) */
    static constexpr PROPERTYKEY kPkeyFriendlyName = {
        { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
    };
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&en))) && en) {
        auto add_flow = [&](EDataFlow flow) {
            IMMDeviceCollection *coll = nullptr;
            if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll)) || !coll) return;
            UINT cnt = 0u;
            (void)coll->GetCount(&cnt);
            for (UINT i = 0u; i < cnt && id < CHRONO_FABRIC_MAX_DEVS_PER_NODE; ++i) {
                IMMDevice *dev = nullptr;
                if (FAILED(coll->Item(i, &dev)) || !dev) continue;
                std::string name;
                IPropertyStore *ps = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                    PROPVARIANT pv{};
                    PropVariantInit(&pv);
                    if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                        const int need = WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, nullptr, 0, nullptr, nullptr);
                        if (need > 1) {
                            name.resize(static_cast<size_t>(need - 1));
                            WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, name.data(), need, nullptr, nullptr);
                        }
                    }
                    PropVariantClear(&pv);
                    ps->Release();
                }
                uint16_t ch = 2u;
                IAudioClient *ac = nullptr;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&ac))) && ac) {
                    WAVEFORMATEX *wfx = nullptr;
                    if (SUCCEEDED(ac->GetMixFormat(&wfx)) && wfx) {
                        if (wfx->nChannels > 0u) {
                            ch = (wfx->nChannels <= 256u) ? wfx->nChannels : 256u;
                        }
                        CoTaskMemFree(wfx);
                    }
                    ac->Release();
                }
                dev->Release();
                if (name.empty()) continue;

                LocalDeviceDesc d{};
                d.dev_id = id++;
                d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalWasapi);
                d.in_channels = (flow == eCapture) ? ch : 0u;
                d.out_channels = (flow == eRender) ? ch : 0u;
                d.is_virtual = false;
                d.is_attached = true;
                d.is_primary_out = (flow == eRender && i == 0u);
                d.name = name;
                d.backend = (flow == eCapture) ? "wasapi-in" : "wasapi-out";
                out.push_back(std::move(d));
            }
            coll->Release();
        };
        add_flow(eRender);
        add_flow(eCapture);
        en->Release();
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();

    /* Add WASAPI Loopback capture endpoint */
    if (id < CHRONO_FABRIC_MAX_DEVS_PER_NODE) {
        out.push_back({ id++, static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalLoopback),
                        2u, 0u, false, true, false, false, 0.0, -120.0f, "Windows System Loopback", "wasapi-loopback" });
    }

    /* Read-only HKLM\SOFTWARE\ASIO scan (lists hardware ASIO interfaces without acquiring exclusive lock) */
    HKEY hAsio = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO", 0, KEY_READ, &hAsio) == ERROR_SUCCESS && hAsio) {
        char sub[128];
        DWORD idx = 0u;
        for (;;) {
            if (id >= CHRONO_FABRIC_MAX_DEVS_PER_NODE) break;
            DWORD sub_len = static_cast<DWORD>(sizeof(sub));
            if (RegEnumKeyExA(hAsio, idx++, sub, &sub_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            std::string aname(sub, sub_len);
            if (aname.find("CrossLink") != std::string::npos) continue;
            uint16_t in_ch = 64u;
            uint16_t out_ch = 64u;
            if (aname.find("256") != std::string::npos || aname.find("MADI") != std::string::npos ||
                aname.find("Dante") != std::string::npos || aname.find("Matrix") != std::string::npos) {
                in_ch = 256u;
                out_ch = 256u;
            }
            HKEY hSub = nullptr;
            if (RegOpenKeyExA(hAsio, aname.c_str(), 0, KEY_READ, &hSub) == ERROR_SUCCESS && hSub) {
                DWORD val = 0u, sz = sizeof(DWORD), typ = 0u;
                if (RegQueryValueExA(hSub, "Channels", nullptr, &typ, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS &&
                    typ == REG_DWORD && val > 0u) {
                    const uint16_t clamped = static_cast<uint16_t>(std::min<DWORD>(val, 256u));
                    in_ch = clamped;
                    out_ch = clamped;
                }
                sz = sizeof(DWORD);
                if (RegQueryValueExA(hSub, "InChannels", nullptr, &typ, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS &&
                    typ == REG_DWORD && val > 0u) {
                    in_ch = static_cast<uint16_t>(std::min<DWORD>(val, 256u));
                }
                sz = sizeof(DWORD);
                if (RegQueryValueExA(hSub, "OutChannels", nullptr, &typ, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS &&
                    typ == REG_DWORD && val > 0u) {
                    out_ch = static_cast<uint16_t>(std::min<DWORD>(val, 256u));
                }
                RegCloseKey(hSub);
            }
            LocalDeviceDesc d{};
            d.dev_id = id++;
            d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalAsio);
            d.in_channels = in_ch;
            d.out_channels = out_ch;
            d.is_virtual = false;
            d.is_attached = true;
            d.is_primary_out = false;
            d.name = aname + " (ASIO)";
            d.backend = "asio";
            out.push_back(std::move(d));
        }
        RegCloseKey(hAsio);
    }
#elif defined(__APPLE__)
    AudioObjectPropertyAddress dev_addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 data_sz = 0u;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &dev_addr, 0u, nullptr, &data_sz) == noErr && data_sz > 0u) {
        const size_t n_devs = static_cast<size_t>(data_sz) / sizeof(AudioDeviceID);
        std::vector<AudioDeviceID> devs(n_devs);
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &dev_addr, 0u, nullptr, &data_sz, devs.data()) == noErr) {
            auto query_scope_channels = [](AudioDeviceID dev, AudioObjectPropertyScope scope) -> uint16_t {
                AudioObjectPropertyAddress cfg_addr = {
                    kAudioDevicePropertyStreamConfiguration,
                    scope,
                    kAudioObjectPropertyElementMain
                };
                UInt32 cfg_sz = 0u;
                if (AudioObjectGetPropertyDataSize(dev, &cfg_addr, 0u, nullptr, &cfg_sz) != noErr || cfg_sz == 0u) return 0u;
                std::vector<uint8_t> buf(cfg_sz);
                if (AudioObjectGetPropertyData(dev, &cfg_addr, 0u, nullptr, &cfg_sz, buf.data()) != noErr) return 0u;
                const auto *abl = reinterpret_cast<const AudioBufferList *>(buf.data());
                uint32_t total = 0u;
                for (UInt32 bi = 0u; bi < abl->mNumberBuffers; ++bi) {
                    total += abl->mBuffers[bi].mNumberChannels;
                }
                return static_cast<uint16_t>(std::min<uint32_t>(total, 256u));
            };
            for (AudioDeviceID dev : devs) {
                if (id >= CHRONO_FABRIC_MAX_DEVS_PER_NODE) break;
                const uint16_t in_ch = query_scope_channels(dev, kAudioDevicePropertyScopeInput);
                const uint16_t out_ch = query_scope_channels(dev, kAudioDevicePropertyScopeOutput);
                if (in_ch == 0u && out_ch == 0u) continue;
                CFStringRef cf_name = nullptr;
                UInt32 nsz = sizeof(cf_name);
                AudioObjectPropertyAddress name_addr = {
                    kAudioDevicePropertyDeviceNameCFString,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain
                };
                std::string dname = "CoreAudio Device";
                if (AudioObjectGetPropertyData(dev, &name_addr, 0u, nullptr, &nsz, &cf_name) == noErr && cf_name) {
                    char tmp[256]{};
                    if (CFStringGetCString(cf_name, tmp, static_cast<CFIndex>(sizeof(tmp)), kCFStringEncodingUTF8)) {
                        dname = tmp;
                    }
                    CFRelease(cf_name);
                }
                LocalDeviceDesc d{};
                d.dev_id = id++;
                d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalCoreAudio);
                d.in_channels = in_ch;
                d.out_channels = out_ch;
                d.is_virtual = false;
                d.is_attached = true;
                d.is_primary_out = (out_ch > 0u && d.dev_id == 3u);
                d.name = std::move(dname);
                d.backend = "coreaudio";
                out.push_back(std::move(d));
            }
        }
    }
#elif defined(__linux__)
    /* Sovereign zero-LGPL ALSA kernel ioctl probe via /dev/snd/pcmC*D*p / c (<= 256 ch) */
    auto query_alsa_max_ch = [](const char *dev_path) -> uint16_t {
        const int fd = ::open(dev_path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) return 0u;
        struct snd_pcm_hw_params hw{};
        hw.rmask = ~0u;
        for (int k = 0; k < SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1; ++k) {
            std::memset(&hw.masks[k], 0xFF, sizeof(hw.masks[k]));
        }
        for (int k = 0; k < SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1; ++k) {
            hw.intervals[k].min = 0u;
            hw.intervals[k].max = ~0u;
        }
        uint16_t max_ch = 2u;
        if (::ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw) == 0) {
            const unsigned idx = static_cast<unsigned>(SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL);
            const unsigned mx = hw.intervals[idx].max;
            if (mx > 0u) max_ch = static_cast<uint16_t>(std::min<unsigned>(mx, 256u));
        }
        ::close(fd);
        return max_ch;
    };
    DIR *dir = ::opendir("/dev/snd");
    if (dir != nullptr) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr && id < CHRONO_FABRIC_MAX_DEVS_PER_NODE) {
            if (std::strncmp(ent->d_name, "pcmC", 4u) != 0) continue;
            const size_t nlen = std::strlen(ent->d_name);
            if (nlen < 6u) continue;
            const char dir_ch = ent->d_name[nlen - 1u];
            if (dir_ch != 'p' && dir_ch != 'c') continue;
            char full[128]{};
            std::snprintf(full, sizeof(full), "/dev/snd/%s", ent->d_name);
            const uint16_t ch = query_alsa_max_ch(full);
            if (ch == 0u) continue;
            LocalDeviceDesc d{};
            d.dev_id = id++;
            d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalAlsa);
            d.in_channels = (dir_ch == 'c') ? ch : 0u;
            d.out_channels = (dir_ch == 'p') ? ch : 0u;
            d.is_virtual = false;
            d.is_attached = true;
            d.is_primary_out = (dir_ch == 'p' && d.dev_id == 3u);
            d.name = std::string("ALSA ") + ent->d_name;
            d.backend = "alsa";
            out.push_back(std::move(d));
        }
        ::closedir(dir);
    }
#else
    const auto phys = AudioIo::list_devices();
    for (const auto &line : phys) {
        if (id >= CHRONO_FABRIC_MAX_DEVS_PER_NODE) break;
        LocalDeviceDesc d{};
        d.dev_id = id++;
        d.is_virtual = false;
        d.is_attached = true;
        d.is_primary_out = (d.dev_id == 3u);
        d.name = line;
        d.in_channels = 2u;
        d.out_channels = 2u;
        d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalAlsa);
        d.backend = "alsa";
        out.push_back(std::move(d));
    }
#endif
    return out;
}

bool MultiDeviceRack::configure_slot(uint8_t slot_id, const LocalDeviceDesc &desc,
                                     uint32_t sample_rate, uint32_t max_block_frames,
                                     bool open_hardware, std::string &err) {
    if (slot_id >= kMaxLocalSlots) { err = "invalid slot_id"; return false; }
    std::lock_guard<std::mutex> lk(m_);
    auto &st = slots_[slot_id];
    if (st.io) { st.io->close(); st.io.reset(); }

    st.desc = desc;
    st.desc.dev_id = slot_id;
    const uint32_t ch = std::max<uint32_t>(2u, std::max<uint32_t>(desc.in_channels, desc.out_channels));
    const uint32_t capped_ch = std::min<uint32_t>(ch, 256u);
    const uint32_t blk = std::max<uint32_t>(max_block_frames, 256u);

    /* Preallocate PolyphaseAsrc for secondary clock domains (0 RT heap allocations!) */
    st.asrc.configure(static_cast<uint16_t>(capped_ch), 24u, false, blk);
    st.asrc.set_step_q32(ulac::sync::ppm_to_step_q32(static_cast<int32_t>(desc.asrc_ppm)));
    st.max_ch = capped_ch;
    st.max_frames = blk;
    st.drift_ppm.store(desc.asrc_ppm, std::memory_order_release);

    if (open_hardware && !desc.is_virtual) {
        AudioIoConfig ac{};
        ac.sample_rate = sample_rate;
        ac.channels = static_cast<uint16_t>(capped_ch);
        ac.input = desc.in_channels > 0u;
        ac.output = desc.out_channels > 0u;
        ac.loopback = (desc.kind == static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalLoopback));
        ac.backend = desc.backend;
        ac.device = (desc.name == "System default") ? std::string() : desc.name;
        auto io = std::make_unique<AudioIo>();
        if (!io->open(ac, err)) {
            st.desc.is_attached = false;
            return false;
        }
        io->arm_playback();
        st.io = std::move(io);
    }
    st.desc.is_attached = true;
    if (desc.is_primary_out) {
        for (uint8_t i = 0u; i < kMaxLocalSlots; ++i) slots_[i].desc.is_primary_out = (i == slot_id);
        primary_out_slot_.store(slot_id, std::memory_order_release);
    }
    return true;
}

void MultiDeviceRack::detach_slot(uint8_t slot_id) {
    if (slot_id >= kMaxLocalSlots) return;
    std::lock_guard<std::mutex> lk(m_);
    auto &st = slots_[slot_id];
    if (st.io) { st.io->close(); st.io.reset(); }
    if (!st.desc.is_virtual) st.desc.is_attached = false;
}

bool MultiDeviceRack::set_primary_output(const std::string &device_name, const std::string &backend,
                                         uint16_t channels, uint32_t sample_rate, std::string &err) {
    LocalDeviceDesc d{};
    d.dev_id = 3u;
    d.name = device_name.empty() ? std::string("System default") : device_name;
    d.backend = backend;
    d.in_channels = 0u;
    d.out_channels = std::max<uint16_t>(2u, channels);
    d.is_virtual = false;
    d.is_primary_out = true;
    d.is_attached = true;
#if defined(_WIN32)
    d.kind = static_cast<uint8_t>(backend == "asio" ? chrono::fabric::DeviceKind::PhysicalAsio : chrono::fabric::DeviceKind::PhysicalWasapi);
#elif defined(__APPLE__)
    d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalCoreAudio);
#else
    d.kind = static_cast<uint8_t>(chrono::fabric::DeviceKind::PhysicalAlsa);
#endif
    return configure_slot(3u, d, sample_rate, 512u, false, err);
}

void MultiDeviceRack::set_master_clock_slot(uint8_t slot_id) noexcept {
    if (slot_id >= kMaxLocalSlots && slot_id != kDevIdLanTrunk && slot_id != 254u && slot_id != 255u) return;
    std::lock_guard<std::mutex> lk(m_);
    for (uint8_t i = 0u; i < kMaxLocalSlots; ++i) slots_[i].desc.is_clock_master = (i == slot_id);
    master_clock_slot_.store(slot_id, std::memory_order_release);
}

void MultiDeviceRack::set_slot_drift_ppm(uint8_t slot_id, double ppm) noexcept {
    if (slot_id >= kMaxLocalSlots) return;
    slots_[slot_id].drift_ppm.store(ppm, std::memory_order_release);
    slots_[slot_id].asrc.set_step_q32(ulac::sync::ppm_to_step_q32(static_cast<int32_t>(ppm)));
    if (std::fabs(ppm) >= 1e-6) {
        LV_DIAG_RECORD(slot_id, LV_DIAG_DOM_AUDIO_RT, LV_DIAG_EVT_ASRC_DRIFT,
                       static_cast<int64_t>(ppm * 1000.0), 0);
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_ASRC_ADJUSTS);
    }
}

uint32_t MultiDeviceRack::process_slot_input_rt(uint8_t slot_id, const int32_t *in_planar,
                                                uint32_t in_frames, uint32_t in_stride,
                                                int32_t *out_planar, uint32_t out_cap_frames,
                                                uint32_t out_stride) noexcept {
    if (slot_id >= kMaxLocalSlots || !in_planar || !out_planar || in_frames == 0u) return 0u;
    auto &st = slots_[slot_id];
    const uint32_t ch = std::min<uint32_t>(st.max_ch, 256u);
    if (ch == 0u) return 0u;
    const double ppm = st.drift_ppm.load(std::memory_order_acquire);
    if (std::fabs(ppm) < 1e-6) {
        const uint32_t n = std::min<uint32_t>(in_frames, out_cap_frames);
        for (uint32_t c = 0u; c < ch; ++c) {
            std::memcpy(out_planar + static_cast<size_t>(c) * out_stride,
                        in_planar  + static_cast<size_t>(c) * in_stride,
                        n * sizeof(int32_t));
        }
        return n;
    }
    uint32_t produced = 0u;
    (void)st.asrc.process_planar(in_planar, in_frames, in_stride,
                                 out_planar, out_cap_frames, out_stride, &produced);
    return produced;
}

std::vector<LocalDeviceDesc> MultiDeviceRack::list_slots() const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<LocalDeviceDesc> v;
    v.reserve(kMaxLocalSlots);
    for (const auto &s : slots_) {
        LocalDeviceDesc d = s.desc;
        d.asrc_ppm = s.drift_ppm.load(std::memory_order_relaxed);
        v.push_back(std::move(d));
    }
    return v;
}

uint64_t MultiDeviceRack::total_xruns() const noexcept {
    uint64_t sum = 0u;
    for (const auto &s : slots_) {
        sum += s.xruns;
        if (s.io) sum += s.io->xruns();
    }
    return sum;
}

} /* namespace crosslink */
