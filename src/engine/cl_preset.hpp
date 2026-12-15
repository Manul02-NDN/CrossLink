/*
 * .clnk presets: a plain UTF-8 "key = value" text file with every EngineConfig field and the TX / RX patchbays
 * (only the entries that differ from the identity map, plus mute / solo masks).
 */
#ifndef CROSSLINK_PRESET_HPP
#define CROSSLINK_PRESET_HPP

#include "cl_engine.hpp"

#include <string>

namespace crosslink {

std::string preset_to_text(const EngineConfig &c, const PatchMap &tx, const PatchMap &rx);
/* returns false (and leaves the outputs untouched) when the text is not a CrossLink preset */
bool preset_from_text(const std::string &text, EngineConfig &c, PatchMap &tx, PatchMap &rx, std::string &err);

bool preset_save(const std::string &path, const EngineConfig &c, const PatchMap &tx, const PatchMap &rx, std::string &err);
bool preset_load(const std::string &path, EngineConfig &c, PatchMap &tx, PatchMap &rx, std::string &err);

/* the per-user preset folder (created on demand): ~/Library/Application Support/CrossLink/Presets, %APPDATA%\CrossLink\Presets */
std::string preset_dir();

} /* namespace crosslink */
#endif
