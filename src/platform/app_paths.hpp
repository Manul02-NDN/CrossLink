#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace cls {

// Returns the per-user persistent configuration directory for CrossLink Controller:
//   - Windows : %APPDATA%/CrossLinkController
//   - macOS   : ~/Library/Application Support/CrossLinkController
//   - Linux   : $XDG_CONFIG_HOME/crosslink-controller (or ~/.config/crosslink-controller)
std::filesystem::path get_config_dir();

// Default persistent state file path (state.json inside get_config_dir()).
std::filesystem::path get_default_state_path();

// Returns candidate system UI font paths with full Latin + Cyrillic/Ukrainian glyph coverage.
std::vector<std::string> get_ui_font_candidates();

// Returns candidate system bold UI font paths (optional fallback to regular).
std::vector<std::string> get_ui_bold_font_candidates();

// Returns candidate system monospace font paths for numeric readouts (dB, ms, IP).
std::vector<std::string> get_mono_font_candidates();

// Returns localized badge text for this host ("Цей Mac" / "Цей ПК" / "Цей хост").
std::string local_host_badge();

}  // namespace cls
