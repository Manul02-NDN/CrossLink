#pragma once

#include <imgui.h>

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

// Draws a crisp, anti-aliased vector icon centered at `center` with diameter `size`.
void draw_icon(ImDrawList* dl, IconId id, ImVec2 center, float size, ImU32 color,
               float thickness = 1.5f);

}  // namespace cls::ui
