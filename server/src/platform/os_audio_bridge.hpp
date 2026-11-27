#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cls {

struct OsAudioDevice {
    std::string uid;
    std::string name;
    int input_channels = 0;
    int output_channels = 0;
    uint32_t sample_rate = 48000;
    bool is_default_in = false;
    bool is_default_out = false;
    bool is_asio = false;
    std::string backend;  // "CoreAudio" / "WASAPI" / "ASIO" / "ALSA"
};

struct OsMidiDevice {
    int index = -1;
    std::string name;
    bool is_input = true;
    bool is_output = false;
    bool is_virtual = false;
};

struct OsNetAdapter {
    std::string id;
    std::string system_name;
    std::string friendly_name;
    std::string ipv4;
    std::string mac;
    std::string type_tag;  // "Ethernet" / "Wi-Fi" / "USB-Eth" / "Virtual"
    uint32_t link_speed_mbps = 0;
    bool is_up = false;
};

// Enumerates physical OS audio interfaces across macOS (CoreAudio), Windows (WASAPI + ASIO), Linux (ALSA).
std::vector<OsAudioDevice> enumerate_os_audio_devices();

// Enumerates OS MIDI devices across macOS (CoreMIDI), Windows (WinMM), Linux (ALSA).
std::vector<OsMidiDevice> enumerate_os_midi_devices();

// Enumerates active network interfaces via CrossLink's native network_interfaces module.
std::vector<OsNetAdapter> enumerate_os_network_adapters(bool include_disconnected = false);

// Best primary IPv4 address for display (falls back to 127.0.0.1 if offline).
std::string detect_primary_ipv4();

}  // namespace cls
