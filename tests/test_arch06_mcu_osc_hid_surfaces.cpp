/*
 * test_arch06_mcu_osc_hid_surfaces — ARCH-06 Sovereign Tactile Control Surfaces verification:
 *   1) MCU 14-bit PitchBend motorized fader exhaustive round-trip (0..16383), unity 0.0 dB exact,
 *      Fader Touch lock, Mute/Solo/Rec/Select, .cfx macro triggers, ON AIR lock, Tally SHM,
 *      and SysEx LCD scribble-strip (F0 00 00 66 14 12 ... F7)
 *   2) Binary OSC 1.0 #bundle + 64-bit NTP timetag zero-alloc parse/emit + UDP loopback + Tally SHM
 *   3) Native HID button panel bridge (StreamDeck-class 0x01 & 64-key bitmask 0x02) -> Macro/Tally/Cartwall/Morph
 *      + RGB/Icon state feedback
 *   4) Strict rt_alloc == 0 across all hot paths
 */
#include "lanvid/mcu_surface.hpp"
#include "lanvid/osc_surface.hpp"
#include "lanvid/hid_surface.hpp"

#include <atomic>
#include <cmath>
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

using namespace lanvid::surface;

int main() {
    int fails = 0;
    auto check = [&](bool cond, const char *msg) {
        if (!cond) {
            std::printf("FAIL: %s\n", msg);
            ++fails;
        }
    };

    /* Local in-memory LanVidTallyArb_v1 SHM block for deterministic cross-surface verification */
    LvTallyArbShm tally_shm{};
    tally_shm.magic = LV_TALLY_ARB_MAGIC;
    tally_shm.version = LV_TALLY_ARB_VERSION;
    tally_shm.struct_size = static_cast<uint32_t>(sizeof(LvTallyArbShm));
    tally_shm.seq = 2u;

    /* =====================================================================
     * 1. MCU 14-bit Motorized Faders, Buttons, Tally SHM & SysEx LCD
     * ===================================================================== */
    McuSurface mcu;
    mcu.attach_tally_shm(&tally_shm, 4242u);

    struct McuCapture {
        uint32_t tx_packets = 0u;
        uint32_t last_tx_len = 0u;
        uint8_t  last_tx[128]{};
        uint32_t macro_hits = 0u;
        uint16_t last_macro = 0u;
        uint32_t onair_hits = 0u;
        uint32_t tally_hits = 0u;
    } mcu_cap{};

    mcu.midi_port().set_loopback_sink([](const uint8_t *d, size_t len, void *ctx) {
        auto *c = static_cast<McuCapture *>(ctx);
        ++c->tx_packets;
        c->last_tx_len = static_cast<uint32_t>(len > sizeof(c->last_tx) ? sizeof(c->last_tx) : len);
        std::memcpy(c->last_tx, d, c->last_tx_len);
    }, &mcu_cap);

    mcu.set_callback([](const McuEvent &ev, void *ctx) {
        auto *c = static_cast<McuCapture *>(ctx);
        if (ev.kind == McuEventKind::CfxMacroTrigger) { ++c->macro_hits; c->last_macro = ev.channel; }
        if (ev.kind == McuEventKind::OnAirToggle)     { ++c->onair_hits; }
        if (ev.kind == McuEventKind::TallyPgmSwitch)  { ++c->tally_hits; }
    }, &mcu_cap);

    uint32_t mcu_roundtrip_errs = 0u;
    {
        RtScope rt;
        /* Exhaustive 14-bit PitchBend round-trip across all 0..16383 values */
        for (uint32_t v = 0u; v <= kMcuPitchMax; ++v) {
            const uint8_t strip = static_cast<uint8_t>(v % 9u);
            const McuMidiPacket3 pkt = McuSurface::encode_fader_14bit(strip, static_cast<uint16_t>(v));
            uint8_t dec_strip = 0xFFu;
            uint16_t dec_val = 0xFFFFu;
            if (!McuSurface::decode_fader_14bit(pkt.b, dec_strip, dec_val) || dec_strip != strip || dec_val != v) {
                ++mcu_roundtrip_errs;
            }
        }

        /* Exact 0.0 dB unity point */
        check(McuSurface::pitch14_to_db(kMcuPitchUnity) == 0.0f, "MCU unity 12288 -> 0.0 dB exact");
        check(McuSurface::db_to_pitch14(0.0f) == kMcuPitchUnity, "MCU 0.0 dB -> 12288 exact");

        /* Process incoming fader move, Mute/Solo/Rec/Select, Touch Lock, Macro, ON AIR, Tally */
        const McuMidiPacket3 f3 = McuSurface::encode_fader_14bit(2u, 10000u);
        check(mcu.process_midi_in(f3.b[0], f3.b[1], f3.b[2]), "MCU fader in");
        check(mcu.strip(2u).fader_14bit == 10000u, "MCU strip 2 stored 14-bit");

        /* Fader Touch suppresses motor feedback */
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteTouchBase + 2u), 0x7Fu), "MCU touch down");
        check(!mcu.send_fader_feedback(2u), "MCU feedback suppressed while touched");
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteTouchBase + 2u), 0x00u), "MCU touch up");
        check(mcu.send_fader_feedback(2u), "MCU feedback sent after release");

        /* Mute / Solo / Rec / Select */
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteMuteBase + 1u), 0x7Fu), "MCU mute");
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteSoloBase + 1u), 0x7Fu), "MCU solo");
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteRecBase + 1u), 0x7Fu), "MCU rec");
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteSelectBase + 3u), 0x7Fu), "MCU select");
        check(mcu.strip(1u).mute && mcu.strip(1u).solo && mcu.strip(1u).rec && mcu.selected_channel() == 3u, "MCU strip flags");

        /* .cfx Macro trigger (F3 = index 2), ON AIR lock, Camera Tally PGM (Cam 3 = index 2) */
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteMacroBase + 2u), 0x7Fu), "MCU macro F3");
        check(mcu.process_midi_in(0x90u, kMcuNoteOnAirLock, 0x7Fu), "MCU ON AIR lock");
        check(mcu.process_midi_in(0x90u, static_cast<uint8_t>(kMcuNoteTallyBase + 2u), 0x7Fu, 1000000000ULL), "MCU Tally cam 3");

        /* SysEx LCD Scribble-Strip encode + transmit + decode round-trip */
        const char names[8][8] = { "HOST 1", "GUEST2", "MUSIC", "STING", "SFX", "ZOOM", "AUX 1", "PGM" };
        check(mcu.send_scribble_strip(0u, names, 8u), "MCU scribble strip TX");
        check(mcu_cap.last_tx_len == 64u, "MCU scribble SysEx 64 bytes");
        check(mcu_cap.last_tx[0] == 0xF0u && mcu_cap.last_tx[1] == 0x00u && mcu_cap.last_tx[2] == 0x00u &&
              mcu_cap.last_tx[3] == 0x66u && mcu_cap.last_tx[4] == 0x14u && mcu_cap.last_tx[5] == 0x12u &&
              mcu_cap.last_tx[6] == 0x00u && mcu_cap.last_tx[63] == 0xF7u, "MCU SysEx header/footer exact");
        uint8_t dec_row = 99u;
        char dec_names[8][8]{};
        check(McuSurface::decode_scribble_strip(mcu_cap.last_tx, mcu_cap.last_tx_len, dec_row, dec_names), "MCU SysEx decode");
        check(dec_row == 0u && std::strncmp(dec_names[0], "HOST 1 ", 7) == 0 && std::strncmp(dec_names[7], "PGM    ", 7) == 0,
              "MCU SysEx names round-trip");
    }
    check(mcu_roundtrip_errs == 0u, "MCU 14-bit exhaustive round-trip 0 errors");
    check(mcu_cap.macro_hits == 1u && mcu_cap.last_macro == 2u, "MCU macro callback");
    check(mcu_cap.onair_hits == 1u && mcu.on_air_lock(), "MCU ON AIR callback");
    check(mcu_cap.tally_hits == 1u && mcu.active_tally_pgm() == 2u, "MCU Tally callback");
    {
        LvTallyArbShm snap{};
        check(lv_tally_arb_read_snapshot(&tally_shm, &snap) == 1 &&
              snap.controllers[LV_TALLY_CTRL_MANUAL].stream_tally[2] == LV_TALLY_PROGRAM,
              "MCU Tally published to LanVidTallyArb_v1");
    }

    /* =====================================================================
     * 2. Binary OSC 1.0 #bundle + 64-bit NTP Timetag + UDP Loopback
     * ===================================================================== */
    OscSurface osc_rx;
    OscSurface osc_tx;
    check(osc_rx.open_udp(0u, "127.0.0.1"), "OSC RX ephemeral UDP open");
    check(osc_tx.open_udp(0u, "127.0.0.1"), "OSC TX ephemeral UDP open");
    osc_rx.attach_tally_shm(&tally_shm, 4242u);

    struct OscCapture {
        uint32_t fader_hits = 0u;
        float    fader_val  = 0.0f;
        uint32_t mute_hits  = 0u;
        uint32_t tally_hits = 0u;
        uint32_t cart_hits  = 0u;
        uint32_t cart_pad   = 0u;
        uint32_t morph_hits = 0u;
        float    morph_sec  = 0.0f;
        uint32_t str_hits   = 0u;
        char     str_val[32]{};
    } osc_cap{};

    osc_rx.set_route_callback([](const OscDispatchedEvent &ev, void *ctx) {
        auto *c = static_cast<OscCapture *>(ctx);
        if (ev.kind == OscRouteKind::ChannelFader && ev.index == 1u) { ++c->fader_hits; c->fader_val = ev.fval; }
        if (ev.kind == OscRouteKind::ChannelMute  && ev.index == 2u && ev.ival == 1) { ++c->mute_hits; }
        if (ev.kind == OscRouteKind::TallyPgm     && ev.index == 4u) { ++c->tally_hits; }
        if (ev.kind == OscRouteKind::CartwallTrigger) { ++c->cart_hits; c->cart_pad = ev.index; }
        if (ev.kind == OscRouteKind::SceneMorph   && ev.index == 2u) { ++c->morph_hits; c->morph_sec = ev.fval; }
    }, &osc_cap);

    osc_rx.set_message_callback([](const OscMessageView &msg, void *ctx) {
        auto *c = static_cast<OscCapture *>(ctx);
        if (msg.address == "/meta/label" && msg.arg_count == 3u && msg.args[2].type == OscArgType::String) {
            ++c->str_hits;
            const size_t n = msg.args[2].str.size() < 31u ? msg.args[2].str.size() : 31u;
            std::memcpy(c->str_val, msg.args[2].str.data(), n);
            c->str_val[n] = '\0';
        }
    }, &osc_cap);

    constexpr uint64_t kNtpTag = 0xEC123456789ABCDEULL;
    {
        RtScope rt;
        OscWriter m1, m2, m3, m4, m5, m6, bundle;
        check(m1.write_message_float("/ch/1/fader", -3.5f), "OSC write fader");
        check(m2.write_message_int("/ch/2/mute", 1), "OSC write mute");
        check(m3.write_message_int("/tally/pgm", 4), "OSC write tally");
        check(m4.write_message_int("/cartwall/50/trigger", 1), "OSC write cartwall");
        check(m5.write_message_float("/scene/2/morph", 2.5f), "OSC write morph");
        check(m6.write_message_int_float_str("/meta/label", 7, 0.75f, "ON_AIR_MAIN"), "OSC write ifs");

        check(bundle.begin_bundle(kNtpTag), "OSC begin bundle");
        check(bundle.add_bundle_element(m1.data(), m1.size()), "OSC add m1");
        check(bundle.add_bundle_element(m2.data(), m2.size()), "OSC add m2");
        check(bundle.add_bundle_element(m3.data(), m3.size()), "OSC add m3");
        check(bundle.add_bundle_element(m4.data(), m4.size()), "OSC add m4");
        check(bundle.add_bundle_element(m5.data(), m5.size()), "OSC add m5");
        check(bundle.add_bundle_element(m6.data(), m6.size()), "OSC add m6");

        check(osc_tx.send_udp(bundle.data(), bundle.size(), "127.0.0.1", osc_rx.bound_port()), "OSC UDP send");
        uint32_t got = 0u;
        for (int tries = 0; tries < 200 && got == 0u; ++tries) {
            got += osc_rx.poll_udp(2000000000ULL);
        }
        check(got == 6u, "OSC bundle 6 messages dispatched over UDP");
    }
    check(osc_rx.last_bundle_timetag() == kNtpTag, "OSC 64-bit NTP timetag preserved");
    check(osc_cap.fader_hits == 1u && std::fabs(osc_cap.fader_val - (-3.5f)) < 1e-5f, "OSC /ch/1/fader");
    check(osc_cap.mute_hits == 1u, "OSC /ch/2/mute");
    check(osc_cap.tally_hits == 1u, "OSC /tally/pgm");
    check(osc_cap.cart_hits == 1u && osc_cap.cart_pad == 50u, "OSC /cartwall/50/trigger");
    check(osc_cap.morph_hits == 1u && std::fabs(osc_cap.morph_sec - 2.5f) < 1e-5f, "OSC /scene/2/morph");
    check(osc_cap.str_hits == 1u && std::strcmp(osc_cap.str_val, "ON_AIR_MAIN") == 0, "OSC string arg");
    {
        LvTallyArbShm snap{};
        check(lv_tally_arb_read_snapshot(&tally_shm, &snap) == 1 &&
              snap.controllers[LV_TALLY_CTRL_MANUAL].stream_tally[3] == LV_TALLY_PROGRAM,
              "OSC Tally PGM 4 published to LanVidTallyArb_v1");
    }

    /* =====================================================================
     * 3. Native HID Button Panel Bridge (StreamDeck-class + RGB/Icon Feedback)
     * ===================================================================== */
    HidSurface hid;
    hid.attach_tally_shm(&tally_shm, 4242u);

    struct HidCapture {
        uint32_t macro_press = 0u;
        uint32_t tally_press = 0u;
        uint32_t cart_press  = 0u;
        uint32_t cart_rel    = 0u;
        uint32_t morph_press = 0u;
        uint32_t led_packets = 0u;
        uint8_t  last_led[64]{};
    } hid_cap{};

    hid.transport().set_loopback_sink([](const uint8_t *d, size_t len, void *ctx) {
        auto *c = static_cast<HidCapture *>(ctx);
        ++c->led_packets;
        const size_t n = len > sizeof(c->last_led) ? sizeof(c->last_led) : len;
        std::memcpy(c->last_led, d, n);
    }, &hid_cap);

    hid.set_callback([](const HidButtonEvent &ev, void *ctx) {
        auto *c = static_cast<HidCapture *>(ctx);
        if (ev.action == HidActionKind::CfxMacro && ev.pressed && ev.target_index == 3u) ++c->macro_press;
        if (ev.action == HidActionKind::TallyPgm && ev.pressed && ev.target_index == 5u) ++c->tally_press;
        if (ev.action == HidActionKind::CartwallPad && ev.target_index == 49u) {
            if (ev.pressed) ++c->cart_press; else ++c->cart_rel;
        }
        if (ev.action == HidActionKind::SceneMorph && ev.pressed && ev.target_index == 1u) ++c->morph_press;
    }, &hid_cap);

    {
        RtScope rt;
        hid.bind_key(0u, HidKeyBinding{ HidActionKind::CfxMacro,    3u,  0.0f, 20, 20, 40, 60, 140, 255, 11u });
        hid.bind_key(1u, HidKeyBinding{ HidActionKind::TallyPgm,    5u,  0.0f, 30, 10, 10, 255, 24, 24,  12u });
        hid.bind_key(2u, HidKeyBinding{ HidActionKind::CartwallPad, 49u, 0.0f, 20, 40, 20, 32, 220, 96,  50u });
        hid.bind_key(3u, HidKeyBinding{ HidActionKind::SceneMorph,  1u,  1.5f, 20, 30, 40, 240, 180, 32, 14u });

        /* StreamDeck 0x01 report: press keys 0, 1, 2 */
        uint8_t rep_down[19]{};
        rep_down[0] = kHidReportIdKeys;
        rep_down[2] = 15u;
        rep_down[4 + 0] = 1u;
        rep_down[4 + 1] = 1u;
        rep_down[4 + 2] = 1u;
        check(hid.process_input_report(rep_down, sizeof(rep_down), 3000000000ULL) == 3u, "HID 0x01 press 3 keys");

        /* StreamDeck 0x01 report: release key 2 */
        rep_down[4 + 2] = 0u;
        check(hid.process_input_report(rep_down, sizeof(rep_down), 3001000000ULL) == 1u, "HID 0x01 release key 2");

        /* Compact 0x02 64-key bitmask report: press key 3 (keep keys 0, 1 down) */
        uint8_t rep_mask[9]{};
        rep_mask[0] = kHidReportIdBitmask;
        rep_mask[1] = static_cast<uint8_t>((1u << 0u) | (1u << 1u) | (1u << 3u));
        check(hid.process_input_report(rep_mask, sizeof(rep_mask), 3002000000ULL) == 1u, "HID 0x02 press key 3");
    }

    check(hid_cap.macro_press == 1u, "HID Macro dispatch");
    check(hid_cap.tally_press == 1u, "HID Tally dispatch");
    check(hid_cap.cart_press == 1u && hid_cap.cart_rel == 1u, "HID Cartwall press+release dispatch");
    check(hid_cap.morph_press == 1u, "HID SceneMorph dispatch");
    check(hid_cap.led_packets >= 5u && hid_cap.last_led[0] == kHidReportIdLedOut && hid_cap.last_led[2] == 3u &&
          hid_cap.last_led[3] == 240u && hid_cap.last_led[6] == 14u, "HID RGB/Icon state feedback");
    {
        LvTallyArbShm snap{};
        check(lv_tally_arb_read_snapshot(&tally_shm, &snap) == 1 &&
              snap.controllers[LV_TALLY_CTRL_MANUAL].stream_tally[5] == LV_TALLY_PROGRAM,
              "HID Tally PGM 6 published to LanVidTallyArb_v1");
    }

    const uint64_t rt_allocs = g_rt_allocs.load(std::memory_order_relaxed);
    check(rt_allocs == 0u, "strict rt_alloc == 0 on MCU/OSC/HID hot paths");

    std::printf("ARCH06_SURFACES mcu_14bit_errs=%u osc_bundle_msgs=%llu hid_events=%llu hid_led_pkts=%u rt_alloc=%llu\n",
                mcu_roundtrip_errs,
                static_cast<unsigned long long>(osc_rx.rx_messages()),
                static_cast<unsigned long long>(hid.event_count()),
                hid_cap.led_packets,
                static_cast<unsigned long long>(rt_allocs));
    std::printf("%s test_arch06_mcu_osc_hid_surfaces failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
