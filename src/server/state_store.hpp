#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "server/server_types.hpp"

namespace cls {

struct PersistedState {
    ProtocolSettings settings{};
    UiPreferences ui{};
    std::vector<HostNode> custom_hosts;  // NVA Hubs + manually added remote hosts
    std::vector<DeviceItem> local_custom_devices;  // Local combined / virtual / manually added devices
    std::map<std::string, std::map<std::string, ChannelRoutePoint>> local_device_routes;  // Local OS dev channel_routes
    std::vector<PatchRoute> routes;
    std::vector<MixerChannel> mixer_channels;
    std::map<std::string, std::vector<MixerChannel>> device_monitor_strips;
    float master_gain_db = 0.0f;
    bool master_mute = false;
    MonitorDspState monitor_dsp{};
    std::vector<LatencyPreset> latency_presets;
    std::vector<RoutingScene> scenes;
};

bool save_persisted_state(const std::filesystem::path& path, const PersistedState& st);
bool load_persisted_state(const std::filesystem::path& path, PersistedState& out);

}  // namespace cls
