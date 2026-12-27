/*
 * LanVid Sovereign Mackie Control Universal (MCU) Control Surface Driver
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT
 *
 * 100% sovereign MIT C++20 header-only bidirectional MCU encoder/decoder over native OS MIDI
 * (WinMM / CoreMIDI / ALSA rawmidi abstraction) with strict zero-allocation (rt_alloc == 0) hot paths:
 *   - 14-bit PitchBend motorized faders (0..16383) for 8 strips + Master fader + Touch lock
 *   - Mute / Solo / Rec / Select note buttons & LED feedback
 *   - SysEx LCD scribble-strip channel names (F0 00 00 66 14 12 <offset> <ascii...> F7)
 *   - .cfx macro triggers (F1..F8), ON AIR broadcast lock, and camera Tally switching (LanVidTallyArb_v1)
 */
#ifndef LANVID_MCU_SURFACE_HPP
#define LANVID_MCU_SURFACE_HPP

#include "lanvid/lv_tally_arb_shm.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#elif defined(__APPLE__)
#  include <CoreMIDI/CoreMIDI.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace lanvid::surface {

constexpr uint32_t kMcuStrips         = 8u;
constexpr uint32_t kMcuMaxChannels    = 256u;
constexpr uint16_t kMcuPitchMax       = 16383u;
constexpr uint16_t kMcuPitchUnity     = 12288u; /* 0.0 dB exact unity mark (0x3000) */
constexpr uint32_t kMcuLcdRowChars    = 56u;    /* 8 strips * 7 chars */
constexpr uint32_t kMcuLcdStripChars  = 7u;
constexpr uint32_t kMcuMaxSysexBytes  = 128u;
constexpr uint32_t kMcuMaxMacros      = 8u;
constexpr uint32_t kMcuMaxTallyCams   = 8u;

/* Standard Mackie Control Universal Note Numbers */
constexpr uint8_t kMcuNoteRecBase     = 0x00u; /* 0x00..0x07 */
constexpr uint8_t kMcuNoteSoloBase    = 0x08u; /* 0x08..0x0F */
constexpr uint8_t kMcuNoteMuteBase    = 0x10u; /* 0x10..0x17 */
constexpr uint8_t kMcuNoteSelectBase  = 0x18u; /* 0x18..0x1F */
constexpr uint8_t kMcuNoteBankLeft    = 0x2Eu;
constexpr uint8_t kMcuNoteBankRight   = 0x2Fu;
constexpr uint8_t kMcuNoteChanLeft    = 0x30u;
constexpr uint8_t kMcuNoteChanRight   = 0x31u;
constexpr uint8_t kMcuNoteMacroBase   = 0x36u; /* F1..F8 -> .cfx macro triggers 0..7 */
constexpr uint8_t kMcuNoteTallyBase   = 0x46u; /* 0x46..0x4D -> Camera Tally PGM 1..8 */
constexpr uint8_t kMcuNoteOnAirLock   = 0x5Fu; /* ON AIR broadcast lock toggle */
constexpr uint8_t kMcuNoteTouchBase   = 0x68u; /* 0x68..0x6F fader touch sensors */

enum class McuEventKind : uint8_t {
    None = 0,
    Fader14Bit,
    MasterFader14Bit,
    FaderTouch,
    MuteToggle,
    SoloToggle,
    RecToggle,
    SelectChannel,
    BankChange,
    CfxMacroTrigger,
    OnAirToggle,
    TallyPgmSwitch
};

struct McuEvent {
    McuEventKind kind       = McuEventKind::None;
    uint16_t     channel    = 0u;   /* logical channel 0..255 or cam/macro index */
    uint16_t     value_14   = 0u;   /* 14-bit raw 0..16383 */
    float        value_db   = 0.0f; /* mapped dB (-60..+12 dB) */
    bool         pressed    = false;
};

struct McuMidiPacket3 {
    uint8_t b[3]{ 0u, 0u, 0u };
};

struct McuSysexPacket {
    std::array<uint8_t, kMcuMaxSysexBytes> bytes{};
    uint32_t                               length = 0u;
};

struct McuStripState {
    uint16_t fader_14bit = kMcuPitchUnity;
    float    fader_db    = 0.0f;
    bool     touched     = false;
    bool     mute        = false;
    bool     solo        = false;
    bool     rec         = false;
    bool     selected    = false;
};

/* Callback invoked synchronously on decode without heap allocation (plain function pointer + ctx) */
using McuEventFn = void (*)(const McuEvent &ev, void *ctx);

/*
 * Native OS MIDI Transport (WinMM / CoreMIDI / ALSA rawmidi) + optional loopback sink for tests.
 * Zero third-party libraries.
 */
class NativeMidiPort {
public:
    using TxSinkFn = void (*)(const uint8_t *data, size_t len, void *ctx);

    NativeMidiPort() noexcept = default;
    ~NativeMidiPort() { close(); }

    NativeMidiPort(const NativeMidiPort &) = delete;
    NativeMidiPort &operator=(const NativeMidiPort &) = delete;

    void set_loopback_sink(TxSinkFn fn, void *ctx) noexcept {
        sink_fn_  = fn;
        sink_ctx_ = ctx;
    }

    static uint32_t os_output_device_count() noexcept {
#if defined(_WIN32)
        return static_cast<uint32_t>(midiOutGetNumDevs());
#elif defined(__APPLE__)
        return static_cast<uint32_t>(MIDIGetNumberOfDestinations());
#else
        return 0u;
#endif
    }

    static uint32_t os_input_device_count() noexcept {
#if defined(_WIN32)
        return static_cast<uint32_t>(midiInGetNumDevs());
#elif defined(__APPLE__)
        return static_cast<uint32_t>(MIDIGetNumberOfSources());
#else
        return 0u;
#endif
    }

    bool open_os_output(uint32_t device_idx) noexcept {
        close();
#if defined(_WIN32)
        if (device_idx >= midiOutGetNumDevs()) return false;
        HMIDIOUT h = nullptr;
        if (midiOutOpen(&h, static_cast<UINT>(device_idx), 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            return false;
        }
        win_out_ = h;
        return true;
#elif defined(__APPLE__)
        if (device_idx >= MIDIGetNumberOfDestinations()) return false;
        if (MIDIClientCreate(CFSTR("LanVidMCU"), nullptr, nullptr, &mac_client_) != noErr) return false;
        if (MIDIOutputPortCreate(mac_client_, CFSTR("LanVidMCUOut"), &mac_out_) != noErr) {
            MIDIClientDispose(mac_client_);
            mac_client_ = 0;
            return false;
        }
        mac_dest_ = MIDIGetDestination(device_idx);
        return mac_dest_ != 0;
#else
        char path[32]{};
        /* /dev/snd/midiC<idx>D0 */
        const char prefix[] = "/dev/snd/midiC";
        std::memcpy(path, prefix, sizeof(prefix) - 1u);
        size_t pos = sizeof(prefix) - 1u;
        path[pos++] = static_cast<char>('0' + (device_idx % 10u));
        path[pos++] = 'D';
        path[pos++] = '0';
        path[pos] = '\0';
        linux_fd_ = ::open(path, O_RDWR | O_NONBLOCK);
        return linux_fd_ >= 0;
#endif
    }

    void close() noexcept {
#if defined(_WIN32)
        if (win_out_) {
            midiOutClose(win_out_);
            win_out_ = nullptr;
        }
#elif defined(__APPLE__)
        if (mac_out_) { MIDIPortDispose(mac_out_); mac_out_ = 0; }
        if (mac_client_) { MIDIClientDispose(mac_client_); mac_client_ = 0; }
        mac_dest_ = 0;
#else
        if (linux_fd_ >= 0) {
            ::close(linux_fd_);
            linux_fd_ = -1;
        }
#endif
    }

    bool send_short(uint8_t b0, uint8_t b1, uint8_t b2) noexcept {
        const uint8_t msg[3] = { b0, b1, b2 };
        if (sink_fn_) {
            sink_fn_(msg, 3u, sink_ctx_);
            return true;
        }
#if defined(_WIN32)
        if (!win_out_) return false;
        const DWORD packed = static_cast<DWORD>(b0) |
                             (static_cast<DWORD>(b1) << 8) |
                             (static_cast<DWORD>(b2) << 16);
        return midiOutShortMsg(win_out_, packed) == MMSYSERR_NOERROR;
#elif defined(__APPLE__)
        if (!mac_out_ || !mac_dest_) return false;
        Byte buf[64]{};
        MIDIPacketList *pl = reinterpret_cast<MIDIPacketList *>(buf);
        MIDIPacket *pkt = MIDIPacketListInit(pl);
        pkt = MIDIPacketListAdd(pl, sizeof(buf), pkt, 0, 3, msg);
        return pkt != nullptr && MIDISend(mac_out_, mac_dest_, pl) == noErr;
#else
        if (linux_fd_ < 0) return false;
        return ::write(linux_fd_, msg, 3u) == 3;
#endif
    }

    bool send_sysex(const uint8_t *data, size_t len) noexcept {
        if (!data || len < 2u || len > kMcuMaxSysexBytes) return false;
        if (sink_fn_) {
            sink_fn_(data, len, sink_ctx_);
            return true;
        }
#if defined(_WIN32)
        if (!win_out_) return false;
        MIDIHDR hdr{};
        hdr.lpData = reinterpret_cast<LPSTR>(const_cast<uint8_t *>(data));
        hdr.dwBufferLength = static_cast<DWORD>(len);
        hdr.dwBytesRecorded = static_cast<DWORD>(len);
        if (midiOutPrepareHeader(win_out_, &hdr, sizeof(hdr)) != MMSYSERR_NOERROR) return false;
        const MMRESULT r = midiOutLongMsg(win_out_, &hdr, sizeof(hdr));
        midiOutUnprepareHeader(win_out_, &hdr, sizeof(hdr));
        return r == MMSYSERR_NOERROR;
#elif defined(__APPLE__)
        if (!mac_out_ || !mac_dest_) return false;
        Byte buf[256]{};
        MIDIPacketList *pl = reinterpret_cast<MIDIPacketList *>(buf);
        MIDIPacket *pkt = MIDIPacketListInit(pl);
        pkt = MIDIPacketListAdd(pl, sizeof(buf), pkt, 0, len, data);
        return pkt != nullptr && MIDISend(mac_out_, mac_dest_, pl) == noErr;
#else
        if (linux_fd_ < 0) return false;
        return ::write(linux_fd_, data, len) == static_cast<ssize_t>(len);
#endif
    }

private:
    TxSinkFn sink_fn_  = nullptr;
    void    *sink_ctx_ = nullptr;
#if defined(_WIN32)
    HMIDIOUT win_out_ = nullptr;
#elif defined(__APPLE__)
    MIDIClientRef   mac_client_ = 0;
    MIDIPortRef     mac_out_    = 0;
    MIDIEndpointRef mac_dest_   = 0;
#else
    int linux_fd_ = -1;
#endif
};

class McuSurface {
public:
    McuSurface() noexcept = default;

    void set_callback(McuEventFn fn, void *ctx) noexcept {
        cb_     = fn;
        cb_ctx_ = ctx;
    }

    void attach_tally_shm(LvTallyArbShm *shm, uint32_t pid = 0u) noexcept {
        tally_shm_ = shm;
        tally_pid_ = pid;
    }

    NativeMidiPort &midi_port() noexcept { return port_; }
    const NativeMidiPort &midi_port() const noexcept { return port_; }

    /* ---- 14-bit PitchBend <-> dB mapping (unity 0.0 dB == 12288 exact) ---- */
    static float pitch14_to_db(uint16_t raw14) noexcept {
        if (raw14 > kMcuPitchMax) raw14 = kMcuPitchMax;
        if (raw14 == kMcuPitchUnity) return 0.0f;
        if (raw14 < kMcuPitchUnity) {
            const float norm = static_cast<float>(raw14) / static_cast<float>(kMcuPitchUnity);
            return -60.0f * (1.0f - norm);
        }
        const float norm = static_cast<float>(raw14 - kMcuPitchUnity) /
                           static_cast<float>(kMcuPitchMax - kMcuPitchUnity);
        return 12.0f * norm;
    }

    static uint16_t db_to_pitch14(float db) noexcept {
        if (db == 0.0f) return kMcuPitchUnity;
        if (db <= -60.0f) return 0u;
        if (db >= 12.0f) return kMcuPitchMax;
        if (db < 0.0f) {
            const float norm = 1.0f + (db / 60.0f);
            return static_cast<uint16_t>(std::lround(norm * static_cast<float>(kMcuPitchUnity)));
        }
        const float norm = db / 12.0f;
        return static_cast<uint16_t>(kMcuPitchUnity +
               static_cast<uint16_t>(std::lround(norm * static_cast<float>(kMcuPitchMax - kMcuPitchUnity))));
    }

    /* ---- 14-bit PitchBend encode/decode (exact 0..16383 round-trip) ---- */
    static McuMidiPacket3 encode_fader_14bit(uint8_t strip0_8, uint16_t raw14) noexcept {
        if (strip0_8 > 8u) strip0_8 = 8u;
        if (raw14 > kMcuPitchMax) raw14 = kMcuPitchMax;
        McuMidiPacket3 p{};
        p.b[0] = static_cast<uint8_t>(0xE0u | (strip0_8 & 0x0Fu));
        p.b[1] = static_cast<uint8_t>(raw14 & 0x7Fu);
        p.b[2] = static_cast<uint8_t>((raw14 >> 7u) & 0x7Fu);
        return p;
    }

    static bool decode_fader_14bit(const uint8_t msg[3], uint8_t &strip_out, uint16_t &raw14_out) noexcept {
        if ((msg[0] & 0xF0u) != 0xE0u) return false;
        const uint8_t ch = static_cast<uint8_t>(msg[0] & 0x0Fu);
        if (ch > 8u) return false;
        strip_out = ch;
        raw14_out = static_cast<uint16_t>((static_cast<uint16_t>(msg[2] & 0x7Fu) << 7u) |
                                          static_cast<uint16_t>(msg[1] & 0x7Fu));
        return true;
    }

    /* ---- SysEx LCD Scribble-Strip Encoder/Decoder: F0 00 00 66 14 12 <offset> <56 ascii> F7 ---- */
    static McuSysexPacket encode_scribble_strip(uint8_t row0_1, const char (*names)[8], uint32_t count = kMcuStrips) noexcept {
        McuSysexPacket pkt{};
        uint32_t pos = 0u;
        pkt.bytes[pos++] = 0xF0u;
        pkt.bytes[pos++] = 0x00u;
        pkt.bytes[pos++] = 0x00u;
        pkt.bytes[pos++] = 0x66u;
        pkt.bytes[pos++] = 0x14u;
        pkt.bytes[pos++] = 0x12u;
        pkt.bytes[pos++] = (row0_1 == 0u) ? 0x00u : static_cast<uint8_t>(kMcuLcdRowChars);

        const uint32_t n = (count > kMcuStrips) ? kMcuStrips : count;
        for (uint32_t s = 0u; s < kMcuStrips; ++s) {
            const char *src = (names && s < n) ? names[s] : "";
            bool ended = false;
            for (uint32_t c = 0u; c < kMcuLcdStripChars; ++c) {
                char ch = ' ';
                if (!ended && src[c] != '\0') {
                    const uint8_t u = static_cast<uint8_t>(src[c]);
                    ch = (u >= 0x20u && u <= 0x7Eu) ? src[c] : ' ';
                } else {
                    ended = true;
                }
                pkt.bytes[pos++] = static_cast<uint8_t>(ch);
            }
        }
        pkt.bytes[pos++] = 0xF7u;
        pkt.length = pos; /* 7 header + 56 chars + 1 F7 = 64 bytes */
        return pkt;
    }

    static bool decode_scribble_strip(const uint8_t *data, size_t len, uint8_t &row_out, char out_names[kMcuStrips][8]) noexcept {
        if (!data || len < 9u || data[0] != 0xF0u || data[len - 1u] != 0xF7u) return false;
        if (data[1] != 0x00u || data[2] != 0x00u || data[3] != 0x66u || data[4] != 0x14u || data[5] != 0x12u) {
            return false;
        }
        const uint8_t offset = data[6];
        row_out = (offset >= kMcuLcdRowChars) ? 1u : 0u;
        const size_t payload_len = len - 8u;
        for (uint32_t s = 0u; s < kMcuStrips; ++s) {
            for (uint32_t c = 0u; c < kMcuLcdStripChars; ++c) {
                const size_t idx = s * kMcuLcdStripChars + c;
                out_names[s][c] = (idx < payload_len) ? static_cast<char>(data[7u + idx]) : ' ';
            }
            out_names[s][7] = '\0';
        }
        return true;
    }

    static McuMidiPacket3 encode_led(uint8_t note, bool on) noexcept {
        return McuMidiPacket3{ { 0x90u, static_cast<uint8_t>(note & 0x7Fu), on ? uint8_t{0x7Fu} : uint8_t{0x00u} } };
    }

    /* ---- Incoming 3-byte MIDI message decoder & state dispatcher (rt_alloc == 0) ---- */
    bool process_midi_in(uint8_t b0, uint8_t b1, uint8_t b2, uint64_t now_ns = 0u) noexcept {
        const uint8_t msg[3] = { b0, b1, b2 };
        McuEvent ev{};

        /* 1. 14-bit Pitch Bend Motorized Faders (0..7 = strips, 8 = Master) */
        uint8_t strip = 0u;
        uint16_t raw14 = 0u;
        if (decode_fader_14bit(msg, strip, raw14)) {
            const float db = pitch14_to_db(raw14);
            if (strip < kMcuStrips) {
                const uint32_t ch = (bank_offset_ + strip) % kMcuMaxChannels;
                strips_[ch].fader_14bit = raw14;
                strips_[ch].fader_db = db;
                ev.kind = McuEventKind::Fader14Bit;
                ev.channel = static_cast<uint16_t>(ch);
            } else {
                master_fader_14_ = raw14;
                master_fader_db_ = db;
                ev.kind = McuEventKind::MasterFader14Bit;
                ev.channel = 0u;
            }
            ev.value_14 = raw14;
            ev.value_db = db;
            rx_count_.fetch_add(1u, std::memory_order_relaxed);
            if (cb_) cb_(ev, cb_ctx_);
            return true;
        }

        /* 2. Note On / Off Buttons */
        if ((b0 & 0xF0u) == 0x90u || (b0 & 0xF0u) == 0x80u) {
            const bool pressed = ((b0 & 0xF0u) == 0x90u) && (b2 > 0u);
            const uint8_t note = static_cast<uint8_t>(b1 & 0x7Fu);

            /* Fader Touch (0x68..0x6F) — both press & release matter */
            if (note >= kMcuNoteTouchBase && note < kMcuNoteTouchBase + kMcuStrips) {
                const uint32_t ch = (bank_offset_ + (note - kMcuNoteTouchBase)) % kMcuMaxChannels;
                strips_[ch].touched = pressed;
                ev.kind = McuEventKind::FaderTouch;
                ev.channel = static_cast<uint16_t>(ch);
                ev.pressed = pressed;
                rx_count_.fetch_add(1u, std::memory_order_relaxed);
                if (cb_) cb_(ev, cb_ctx_);
                return true;
            }

            if (!pressed) return true; /* button release ignored for momentary toggles */

            if (note >= kMcuNoteRecBase && note < kMcuNoteRecBase + kMcuStrips) {
                const uint32_t ch = (bank_offset_ + (note - kMcuNoteRecBase)) % kMcuMaxChannels;
                strips_[ch].rec = !strips_[ch].rec;
                ev.kind = McuEventKind::RecToggle;
                ev.channel = static_cast<uint16_t>(ch);
                ev.pressed = strips_[ch].rec;
            } else if (note >= kMcuNoteSoloBase && note < kMcuNoteSoloBase + kMcuStrips) {
                const uint32_t ch = (bank_offset_ + (note - kMcuNoteSoloBase)) % kMcuMaxChannels;
                strips_[ch].solo = !strips_[ch].solo;
                ev.kind = McuEventKind::SoloToggle;
                ev.channel = static_cast<uint16_t>(ch);
                ev.pressed = strips_[ch].solo;
            } else if (note >= kMcuNoteMuteBase && note < kMcuNoteMuteBase + kMcuStrips) {
                const uint32_t ch = (bank_offset_ + (note - kMcuNoteMuteBase)) % kMcuMaxChannels;
                strips_[ch].mute = !strips_[ch].mute;
                ev.kind = McuEventKind::MuteToggle;
                ev.channel = static_cast<uint16_t>(ch);
                ev.pressed = strips_[ch].mute;
            } else if (note >= kMcuNoteSelectBase && note < kMcuNoteSelectBase + kMcuStrips) {
                const uint32_t ch = (bank_offset_ + (note - kMcuNoteSelectBase)) % kMcuMaxChannels;
                selected_ch_ = ch;
                strips_[ch].selected = true;
                ev.kind = McuEventKind::SelectChannel;
                ev.channel = static_cast<uint16_t>(ch);
                ev.pressed = true;
            } else if (note == kMcuNoteBankLeft) {
                bank_offset_ = (bank_offset_ >= kMcuStrips) ? (bank_offset_ - kMcuStrips) : 0u;
                ev.kind = McuEventKind::BankChange;
                ev.channel = static_cast<uint16_t>(bank_offset_);
                ev.pressed = true;
            } else if (note == kMcuNoteBankRight) {
                if (bank_offset_ + kMcuStrips < kMcuMaxChannels) bank_offset_ += kMcuStrips;
                ev.kind = McuEventKind::BankChange;
                ev.channel = static_cast<uint16_t>(bank_offset_);
                ev.pressed = true;
            } else if (note == kMcuNoteChanLeft) {
                if (bank_offset_ > 0u) --bank_offset_;
                ev.kind = McuEventKind::BankChange;
                ev.channel = static_cast<uint16_t>(bank_offset_);
                ev.pressed = true;
            } else if (note == kMcuNoteChanRight) {
                if (bank_offset_ + 1u < kMcuMaxChannels) ++bank_offset_;
                ev.kind = McuEventKind::BankChange;
                ev.channel = static_cast<uint16_t>(bank_offset_);
                ev.pressed = true;
            } else if (note >= kMcuNoteMacroBase && note < kMcuNoteMacroBase + kMcuMaxMacros) {
                const uint16_t macro_id = static_cast<uint16_t>(note - kMcuNoteMacroBase);
                last_macro_id_ = macro_id;
                ev.kind = McuEventKind::CfxMacroTrigger;
                ev.channel = macro_id;
                ev.pressed = true;
            } else if (note == kMcuNoteOnAirLock) {
                on_air_lock_ = !on_air_lock_;
                ev.kind = McuEventKind::OnAirToggle;
                ev.pressed = on_air_lock_;
            } else if (note >= kMcuNoteTallyBase && note < kMcuNoteTallyBase + kMcuMaxTallyCams) {
                const uint16_t cam_idx = static_cast<uint16_t>(note - kMcuNoteTallyBase); /* 0..7 */
                active_tally_pgm_ = cam_idx;
                publish_tally_pgm(cam_idx, now_ns);
                ev.kind = McuEventKind::TallyPgmSwitch;
                ev.channel = cam_idx;
                ev.pressed = true;
            } else {
                return false;
            }

            rx_count_.fetch_add(1u, std::memory_order_relaxed);
            if (cb_) cb_(ev, cb_ctx_);
            return true;
        }
        return false;
    }

    /* Motor fader feedback: suppressed when operator is touching the fader! */
    bool send_fader_feedback(uint8_t strip0_7) noexcept {
        if (strip0_7 >= kMcuStrips) return false;
        const uint32_t ch = (bank_offset_ + strip0_7) % kMcuMaxChannels;
        if (strips_[ch].touched) return false;
        const McuMidiPacket3 p = encode_fader_14bit(strip0_7, strips_[ch].fader_14bit);
        return port_.send_short(p.b[0], p.b[1], p.b[2]);
    }

    bool send_scribble_strip(uint8_t row0_1, const char (*names)[8], uint32_t count = kMcuStrips) noexcept {
        const McuSysexPacket pkt = encode_scribble_strip(row0_1, names, count);
        return port_.send_sysex(pkt.bytes.data(), pkt.length);
    }

    const McuStripState &strip(uint32_t ch) const noexcept { return strips_[ch % kMcuMaxChannels]; }
    McuStripState &strip(uint32_t ch) noexcept { return strips_[ch % kMcuMaxChannels]; }
    uint16_t master_fader_14bit() const noexcept { return master_fader_14_; }
    float    master_fader_db() const noexcept { return master_fader_db_; }
    uint32_t bank_offset() const noexcept { return bank_offset_; }
    uint32_t selected_channel() const noexcept { return selected_ch_; }
    bool     on_air_lock() const noexcept { return on_air_lock_; }
    uint16_t last_macro_id() const noexcept { return last_macro_id_; }
    uint16_t active_tally_pgm() const noexcept { return active_tally_pgm_; }
    uint64_t rx_count() const noexcept { return rx_count_.load(std::memory_order_relaxed); }

private:
    void publish_tally_pgm(uint16_t cam_idx, uint64_t now_ns) noexcept {
        if (!tally_shm_ || cam_idx >= LV_TALLY_MAX_STREAMS) return;
        uint8_t tallies[LV_TALLY_MAX_STREAMS]{};
        tallies[cam_idx] = static_cast<uint8_t>(LV_TALLY_PROGRAM);
        ++tally_epoch_;
        const uint64_t hb = (now_ns != 0u) ? now_ns : (tally_epoch_ * 1000000ULL);
        lv_tally_arb_write_controller(tally_shm_, LV_TALLY_CTRL_MANUAL, tally_epoch_, hb, tally_pid_, tallies);
    }

    NativeMidiPort port_;
    McuEventFn     cb_     = nullptr;
    void          *cb_ctx_ = nullptr;
    LvTallyArbShm *tally_shm_ = nullptr;
    uint32_t       tally_pid_ = 0u;
    uint64_t       tally_epoch_ = 0u;

    std::array<McuStripState, kMcuMaxChannels> strips_{};
    uint16_t master_fader_14_  = kMcuPitchUnity;
    float    master_fader_db_  = 0.0f;
    uint32_t bank_offset_      = 0u;
    uint32_t selected_ch_      = 0u;
    bool     on_air_lock_      = false;
    uint16_t last_macro_id_    = 0u;
    uint16_t active_tally_pgm_ = 0u;
    std::atomic<uint64_t> rx_count_{0u};
};

} /* namespace lanvid::surface */
#endif /* LANVID_MCU_SURFACE_HPP */
