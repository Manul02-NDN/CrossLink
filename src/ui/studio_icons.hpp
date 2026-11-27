#pragma once

#include <imgui.h>

#include <string>

#include "server/server_types.hpp"

namespace cls::ui {

enum class IconId {
    kNone = 0,
    kLogoWave,
    kDevicesTab,
    kRoutingTab,
    kMonitoringTab,
    kComputer,
    kLaptop,
    kPhone,
    kMusicNote,
    kHeadphones,
    kSpeaker,
    kMic,
    kAudioWave,
    kSliders,
    kMidiPort,
    kCombined,
    kNvaHub,
    kRadio,
    kMatrixGrid,
    kNodeGraph,
    kRefresh,
    kLinkChain,
    kEditPencil,
    kTrash,
    kCloseX,
    kChevronRight,
    kChevronDown,
    kChevronUp,
    kShield,
    kClock,
    kMobileDevice,
    kMoon,
    kSun,
    kDotsMore,
    kAutoLayout,
    kMenuLines,
    kPlus,
    kArrowRight,
    kArrowLeft,
    kHelp,
    kStop,
    kVolume,
    kMute,
    kCheck,
    kFx,
    kWifi,
    kServer
};

struct PickerIconDef {
    const char* key;
    const char* label;
    IconId icon;
};

constexpr int kPickerIconCount = 14;
const PickerIconDef* get_picker_icons();

// Maps picker key ("hub", "mic", "headphones", ...) to IconId.
IconId icon_from_key(const std::string& key, IconId fallback);

// Automatic keyword-based icon picker (Ukrainian & English rules from LANVID_FULL_SPEC §2.4).
IconId auto_pick_icon_id(const std::string& name, IconId fallback);

// Consistent resolvers for HostNode and DeviceItem.
IconId resolve_host_icon(const HostNode& h);
IconId resolve_device_icon(const DeviceItem& d);

// Draws a crisp, anti-aliased vector icon centered at `center` with diameter `size`.
void draw_icon(ImDrawList* dl, IconId id, ImVec2 center, float size, ImU32 color,
               float thickness = 1.5f);

}  // namespace cls::ui
