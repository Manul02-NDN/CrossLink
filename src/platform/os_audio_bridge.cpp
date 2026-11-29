#include "platform/os_audio_bridge.hpp"

#include <algorithm>
#include <map>

#include "audio/multi_device_matrix.hpp"
#include "common/network_interfaces.hpp"
#include "midi/midi_device_manager.hpp"

#if defined(_WIN32)
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <thread>
#endif

#if defined(CL_SERVER_HAVE_ALSA)
#include <alsa/asoundlib.h>
#endif

namespace cls {

#if defined(_WIN32)
namespace {
std::string win_wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

void enumerate_wasapi_direction(EDataFlow flow, std::map<std::string, OsAudioDevice>& by_name) {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) ||
        !en) {
        return;
    }

    std::string default_id;
    IMMDevice* def_dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &def_dev)) && def_dev) {
        LPWSTR wid = nullptr;
        if (SUCCEEDED(def_dev->GetId(&wid)) && wid) {
            default_id = win_wide_to_utf8(wid);
            CoTaskMemFree(wid);
        }
        def_dev->Release();
    }

    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || !dev) continue;
            std::string uid, name;
            LPWSTR wid = nullptr;
            if (SUCCEEDED(dev->GetId(&wid)) && wid) {
                uid = win_wide_to_utf8(wid);
                CoTaskMemFree(wid);
            }
            IPropertyStore* ps = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                    name = win_wide_to_utf8(pv.pwszVal);
                }
                PropVariantClear(&pv);
                ps->Release();
            }
            int ch = 2;
            uint32_t sr = 48000;
            IAudioClient* ac = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&ac))) &&
                ac) {
                WAVEFORMATEX* wfx = nullptr;
                if (SUCCEEDED(ac->GetMixFormat(&wfx)) && wfx) {
                    ch = std::max(1, int(wfx->nChannels));
                    sr = wfx->nSamplesPerSec ? uint32_t(wfx->nSamplesPerSec) : 48000u;
                    CoTaskMemFree(wfx);
                }
                ac->Release();
            }
            dev->Release();
            if (name.empty()) continue;
            auto& entry = by_name[name];
            if (entry.name.empty()) {
                entry.name = name;
                entry.uid = uid.empty() ? name : uid;
                entry.sample_rate = sr;
                entry.backend = "WASAPI";
            }
            if (flow == eCapture) {
                entry.input_channels = ch;
                entry.is_default_in = (uid == default_id);
            } else {
                // Prefer Render endpoint UID when both Capture & Render share a friendly name.
                if (!uid.empty()) entry.uid = uid;
                entry.output_channels = ch;
                entry.is_default_out = (uid == default_id);
            }
        }
        col->Release();
    }
    en->Release();
}
}  // namespace
#endif

std::vector<OsAudioDevice> enumerate_os_audio_devices() {
    std::vector<OsAudioDevice> result;

#if defined(__APPLE__)
    std::map<std::string, OsAudioDevice> merged;
    const auto ins = cl::list_system_audio_devices(false, true);
    for (const auto& d : ins) {
        auto& e = merged[d.uid.empty() ? d.name : d.uid];
        e.uid = d.uid;
        e.name = d.name;
        e.input_channels = d.channels;
        e.sample_rate = d.sample_rate ? d.sample_rate : 48000u;
        e.is_default_in = d.is_default;
        e.backend = "CoreAudio";
    }
    const auto outs = cl::list_system_audio_devices(true, true);
    for (const auto& d : outs) {
        auto& e = merged[d.uid.empty() ? d.name : d.uid];
        if (e.name.empty()) {
            e.uid = d.uid;
            e.name = d.name;
            e.sample_rate = d.sample_rate ? d.sample_rate : 48000u;
            e.backend = "CoreAudio";
        }
        e.output_channels = d.channels;
        e.is_default_out = d.is_default;
    }
    for (auto& [k, v] : merged) {
        result.push_back(std::move(v));
    }
#elif defined(_WIN32)
    std::map<std::string, OsAudioDevice> by_name;
    // Run WASAPI MTA COM enumeration on a dedicated helper thread so we never pollute
    // the main UI thread's COM STA apartment before SDL_Init() / OleInitialize().
    std::thread wasapi_thr([&]() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool need_uninit = SUCCEEDED(hr);
        enumerate_wasapi_direction(eCapture, by_name);
        enumerate_wasapi_direction(eRender, by_name);
        if (need_uninit) CoUninitialize();
    });
    wasapi_thr.join();
    for (auto& [k, v] : by_name) {
        result.push_back(std::move(v));
    }
    const auto asio = cl::list_external_asio_drivers(true);
    for (const auto& a : asio) {
        OsAudioDevice d;
        d.uid = a.clsid;
        d.name = a.name + " (ASIO)";
        d.input_channels = 8;
        d.output_channels = 8;
        d.sample_rate = 48000;
        d.is_asio = true;
        d.backend = "ASIO";
        result.push_back(std::move(d));
    }
#elif defined(CL_SERVER_HAVE_ALSA)
    void** hints = nullptr;
    if (snd_device_name_hint(-1, "pcm", &hints) == 0 && hints) {
        for (void** n = hints; *n != nullptr; ++n) {
            char* name = snd_device_name_get_hint(*n, "NAME");
            char* desc = snd_device_name_get_hint(*n, "DESC");
            char* ioid = snd_device_name_get_hint(*n, "IOID");
            if (name) {
                std::string sname(name);
                if (sname != "null" && sname.find("surround") == std::string::npos &&
                    sname.find("hdmi") == std::string::npos) {
                    OsAudioDevice d;
                    d.uid = sname;
                    d.name = desc ? std::string(desc).substr(0, std::string(desc).find('\n')) : sname;
                    d.backend = "ALSA";
                    d.sample_rate = 48000;
                    if (!ioid || std::string(ioid) == "Input") d.input_channels = 2;
                    if (!ioid || std::string(ioid) == "Output") d.output_channels = 2;
                    d.is_default_out = (sname == "default" || sname == "pipewire" || sname == "pulse");
                    d.is_default_in = d.is_default_out;
                    result.push_back(std::move(d));
                }
            }
            if (name) std::free(name);
            if (desc) std::free(desc);
            if (ioid) std::free(ioid);
        }
        snd_device_name_free_hint(hints);
    }
#endif

    // Stable deterministic ordering: default devices first, then higher channel count, then name.
    std::sort(result.begin(), result.end(), [](const OsAudioDevice& a, const OsAudioDevice& b) {
        const int pa = (a.is_asio ? 3 : 0) + (a.is_default_out ? 2 : 0) + (a.is_default_in ? 1 : 0);
        const int pb = (b.is_asio ? 3 : 0) + (b.is_default_out ? 2 : 0) + (b.is_default_in ? 1 : 0);
        if (pa != pb) return pa > pb;
        const int ca = std::max(a.input_channels, a.output_channels);
        const int cb = std::max(b.input_channels, b.output_channels);
        if (ca != cb) return ca > cb;
        return a.name < b.name;
    });
    return result;
}

std::vector<OsMidiDevice> enumerate_os_midi_devices() {
    std::map<std::string, OsMidiDevice> merged;
    const auto ins = cl::list_midi_inputs();
    for (const auto& m : ins) {
        auto& e = merged[m.name];
        e.index = m.index;
        e.name = m.name;
        e.is_input = true;
        e.is_virtual = e.is_virtual || m.is_virtual;
    }
    const auto outs = cl::list_midi_outputs();
    for (const auto& m : outs) {
        auto& e = merged[m.name];
        if (e.name.empty()) {
            e.index = m.index;
            e.name = m.name;
            e.is_input = false;
        }
        e.is_output = true;
        e.is_virtual = e.is_virtual || m.is_virtual;
    }

    std::vector<OsMidiDevice> out;
    out.reserve(merged.size());
    for (auto& [k, v] : merged) {
        out.push_back(std::move(v));
    }
    return out;
}

std::vector<OsNetAdapter> enumerate_os_network_adapters(bool include_disconnected) {
    std::vector<OsNetAdapter> out;
    const auto raw = cl::enumerate_network_interfaces(include_disconnected, false);
    for (const auto& r : raw) {
        OsNetAdapter a;
        a.id = r.id;
        a.system_name = r.system_name;
        a.friendly_name = r.friendly_name.empty() ? r.system_name : r.friendly_name;
        a.ipv4 = r.ipv4_address;
        a.mac = r.mac_address;
        a.type_tag = cl::network_interface_type_tag(r.type);
        a.link_speed_mbps = r.link_speed_mbps;
        a.is_up = r.is_up;
        out.push_back(std::move(a));
    }
    return out;
}

std::string detect_primary_ipv4() {
    const auto nics = enumerate_os_network_adapters(false);
    // Prefer wired Ethernet, then USB Ethernet (USB-LAN), then Wi-Fi.
    for (const char* pref : {"Ethernet", "USB-LAN", "Wi-Fi"}) {
        for (const auto& n : nics) {
            if (n.is_up && !n.ipv4.empty() && n.type_tag == pref) {
                return n.ipv4;
            }
        }
    }
    for (const auto& n : nics) {
        if (n.is_up && !n.ipv4.empty()) return n.ipv4;
    }
    return "127.0.0.1";
}

}  // namespace cls
