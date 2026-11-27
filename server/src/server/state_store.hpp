#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "server/server_types.hpp"

namespace cls {

// Persisted configuration for pure CrossLink Hardware-to-Protocol Server (v3).
struct PersistedState {
    ServerSettings settings{};
    UiPreferences ui{};
    std::vector<std::string> enabled_device_uids;
    bool has_saved_device_selection = false;
};

bool save_persisted_state(const std::filesystem::path& path, const PersistedState& st);
bool load_persisted_state(const std::filesystem::path& path, PersistedState& out);

}  // namespace cls
