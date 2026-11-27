#include "ui/studio_icons.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace cls::ui {

namespace {

bool contains_ci(const std::string& haystack, const char* needle) {
    if (!needle || !*needle) return false;
    std::string h = haystack;
    std::string n = needle;
    auto to_low = [](std::string& s) {
        for (char& ch : s) {
            if (static_cast<unsigned char>(ch) < 128) {
                ch = char(std::tolower(static_cast<unsigned char>(ch)));
            }
        }
    };
    to_low(h);
    to_low(n);
    return h.find(n) != std::string::npos;
}

bool matches_any(const std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words) {
        if (contains_ci(s, w)) return true;
    }
    return false;
}

}  // namespace

const PickerIconDef* get_picker_icons() {
    static const PickerIconDef kIcons[kPickerIconCount] = {
        {"hub", "Хаб / Мережа", IconId::kNvaHub},
        {"mic", "Мікрофон / Вокал", IconId::kMic},
        {"headphones", "Навушники / Монітор", IconId::kHeadphones},
        {"speaker", "Колонки / Сцена", IconId::kSpeaker},
        {"music", "Інструменти / Музика", IconId::kMusicNote},
        {"wave", "Аудіосигнал", IconId::kAudioWave},
        {"midi", "MIDI / Клавіші", IconId::kMidiPort},
        {"sliders", "Мікшер / Шина", IconId::kSliders},
        {"combine", "Комбінований", IconId::kCombined},
        {"routing", "Міст / Маршрут", IconId::kRoutingTab},
        {"laptop", "Ноутбук / Mac", IconId::kLaptop},
        {"desktop", "Комп'ютер / ПК", IconId::kComputer},
        {"phone", "Смартфон", IconId::kPhone},
        {"radio", "Трансляція / Стрім", IconId::kRadio},
    };
    return kIcons;
}

IconId icon_from_key(const std::string& key, IconId fallback) {
    if (key.empty()) return fallback;
    const auto* list = get_picker_icons();
    for (int i = 0; i < kPickerIconCount; ++i) {
        if (key == list[i].key) return list[i].icon;
    }
    return fallback;
}

IconId auto_pick_icon_id(const std::string& name, IconId fallback) {
    if (name.empty()) return fallback;
    if (matches_any(name, {"вокал", "Вокал", "vocal", "мікроф", "Мікроф", "mic", "голос"})) {
        return IconId::kMic;
    }
    if (matches_any(name, {"навуш", "Навуш", "вушн", "Вушн", "iem", "headphone", "airpod", "ear"})) {
        return IconId::kHeadphones;
    }
    if (matches_any(name, {"колон", "Колон", "сцен", "foh", "speaker", "моніт", "Моніт"})) {
        return IconId::kSpeaker;
    }
    if (matches_any(name, {"гітар", "Гітар", "бас", "Бас", "бараб", "Бараб", "drum", "guitar",
                           "piano", "синт", "Синт", "music"})) {
        return IconId::kMusicNote;
    }
    if (matches_any(name, {"midi", "міді", "Міді", "arturia", "keylab", "клавіш", "Клавіш", "controller"})) {
        return IconId::kMidiPort;
    }
    if (matches_any(name, {"ефір", "стрім", "stream", "radio", "obs", "транс"})) {
        return IconId::kRadio;
    }
    if (matches_any(name, {"шина", "Шина", "bus", "ableton", "daw", "мікш", "asio", "shm"})) {
        return IconId::kSliders;
    }
    if (matches_any(name, {"комб", "Комб", "aggreg"})) {
        return IconId::kCombined;
    }
    if (matches_any(name, {"міст", "Міст", "bridge", "route", "маршрут"})) {
        return IconId::kRoutingTab;
    }
    if (matches_any(name, {"macbook", "laptop", "ноут", "макбук", "mac"})) {
        return IconId::kLaptop;
    }
    if (matches_any(name, {"windows", "linux", "studio-pc", "server", "комп", "main"})) {
        return IconId::kComputer;
    }
    if (matches_any(name, {"iphone", "android", "pixel", "phone", "смартф"})) {
        return IconId::kPhone;
    }
    if (matches_any(name, {"hub", "хаб", "Хаб", "nva"})) {
        return IconId::kNvaHub;
    }
    return fallback;
}

IconId resolve_host_icon(const HostNode& h) {
    const IconId fb = h.is_nva_hub
                          ? IconId::kNvaHub
                          : (h.is_mobile_monitor || h.os == "iOS" || h.os == "Android"
                                 ? IconId::kPhone
                                 : (h.os == "macOS" ? IconId::kLaptop : IconId::kComputer));
    if (!h.custom_icon.empty()) return icon_from_key(h.custom_icon, fb);
    return auto_pick_icon_id(h.name, fb);
}

IconId resolve_device_icon(const DeviceItem& d) {
    IconId fb = IconId::kAudioWave;
    if (d.category == DeviceCategory::kCombined) fb = IconId::kCombined;
    else if (d.category == DeviceCategory::kVirtual) fb = IconId::kSliders;
    else if (d.is_midi) fb = IconId::kMidiPort;
    else {
        switch (d.icon) {
            case DeviceIconKind::kHeadphones: fb = IconId::kHeadphones; break;
            case DeviceIconKind::kMicrophone: fb = IconId::kMic; break;
            case DeviceIconKind::kVirtualBus: fb = IconId::kSliders; break;
            case DeviceIconKind::kMonitorBus: fb = IconId::kMic; break;
            default: fb = IconId::kAudioWave; break;
        }
    }
    if (!d.custom_icon.empty()) return icon_from_key(d.custom_icon, fb);
    return auto_pick_icon_id(d.name, fb);
}

void draw_icon(ImDrawList* dl, IconId id, ImVec2 c, float s, ImU32 col, float t) {
    if (!dl || id == IconId::kNone) return;
    const float r = s * 0.5f;
    const float th = t * (s / 16.0f);
    const float tk = th < 1.1f ? 1.1f : th;

    switch (id) {
        case IconId::kLogoWave: {
            ImVec2 pts[7] = {
                {c.x - r * 0.65f, c.y},
                {c.x - r * 0.35f, c.y},
                {c.x - r * 0.16f, c.y - r * 0.52f},
                {c.x + r * 0.08f, c.y + r * 0.52f},
                {c.x + r * 0.28f, c.y - r * 0.22f},
                {c.x + r * 0.44f, c.y},
                {c.x + r * 0.65f, c.y},
            };
            dl->AddPolyline(pts, 7, col, 0, tk * 1.25f);
            break;
        }
        case IconId::kDevicesTab: {
            dl->AddRect({c.x - r * 0.78f, c.y - r * 0.52f}, {c.x + r * 0.22f, c.y + r * 0.22f},
                        col, s * 0.10f, 0, tk);
            dl->AddLine({c.x - r * 0.44f, c.y + r * 0.54f}, {c.x - r * 0.10f, c.y + r * 0.54f}, col, tk);
            dl->AddLine({c.x - r * 0.28f, c.y + r * 0.22f}, {c.x - r * 0.28f, c.y + r * 0.54f}, col, tk);
            dl->AddRect({c.x + r * 0.36f, c.y - r * 0.22f}, {c.x + r * 0.78f, c.y + r * 0.62f},
                        col, s * 0.10f, 0, tk);
            break;
        }
        case IconId::kComputer: {
            dl->AddRect({c.x - r * 0.72f, c.y - r * 0.56f}, {c.x + r * 0.72f, c.y + r * 0.28f},
                        col, s * 0.12f, 0, tk);
            dl->AddLine({c.x, c.y + r * 0.28f}, {c.x, c.y + r * 0.58f}, col, tk);
            dl->AddLine({c.x - r * 0.36f, c.y + r * 0.58f}, {c.x + r * 0.36f, c.y + r * 0.58f}, col, tk);
            break;
        }
        case IconId::kLaptop: {
            dl->AddRect({c.x - r * 0.68f, c.y - r * 0.52f}, {c.x + r * 0.68f, c.y + r * 0.30f},
                        col, s * 0.12f, 0, tk);
            dl->AddLine({c.x - r * 0.86f, c.y + r * 0.54f}, {c.x + r * 0.86f, c.y + r * 0.54f},
                        col, tk * 1.15f);
            break;
        }
        case IconId::kRoutingTab:
        case IconId::kNodeGraph: {
            dl->AddRect({c.x - r * 0.70f, c.y - r * 0.70f}, {c.x - r * 0.14f, c.y - r * 0.14f},
                        col, s * 0.10f, 0, tk);
            dl->AddRect({c.x + r * 0.14f, c.y + r * 0.14f}, {c.x + r * 0.70f, c.y + r * 0.70f},
                        col, s * 0.10f, 0, tk);
            ImVec2 pts[3] = {{c.x - r * 0.14f, c.y - r * 0.42f},
                             {c.x + r * 0.42f, c.y - r * 0.42f},
                             {c.x + r * 0.42f, c.y + r * 0.14f}};
            dl->AddPolyline(pts, 3, col, 0, tk);
            break;
        }
        case IconId::kMonitoringTab:
        case IconId::kAudioWave: {
            const float xs[5] = {-0.62f, -0.31f, 0.0f, 0.31f, 0.62f};
            const float hs[5] = {0.26f, 0.56f, 0.78f, 0.46f, 0.22f};
            for (int i = 0; i < 5; ++i) {
                dl->AddLine({c.x + r * xs[i], c.y - r * hs[i]},
                            {c.x + r * xs[i], c.y + r * hs[i]}, col, tk * 1.15f);
            }
            break;
        }
        case IconId::kPhone:
        case IconId::kMobileDevice: {
            dl->AddRect({c.x - r * 0.46f, c.y - r * 0.74f}, {c.x + r * 0.46f, c.y + r * 0.74f},
                        col, s * 0.14f, 0, tk);
            dl->AddCircleFilled({c.x, c.y + r * 0.48f}, r * 0.10f, col, 8);
            break;
        }
        case IconId::kMusicNote: {
            dl->AddLine({c.x - r * 0.25f, c.y + r * 0.45f}, {c.x - r * 0.25f, c.y - r * 0.48f}, col, tk);
            dl->AddLine({c.x + r * 0.45f, c.y + r * 0.32f}, {c.x + r * 0.45f, c.y - r * 0.60f}, col, tk);
            dl->AddLine({c.x - r * 0.25f, c.y - r * 0.48f}, {c.x + r * 0.45f, c.y - r * 0.60f}, col, tk * 1.3f);
            dl->AddCircleFilled({c.x - r * 0.40f, c.y + r * 0.48f}, r * 0.20f, col, 12);
            dl->AddCircleFilled({c.x + r * 0.30f, c.y + r * 0.36f}, r * 0.20f, col, 12);
            break;
        }
        case IconId::kHeadphones: {
            dl->PathArcTo({c.x, c.y + r * 0.08f}, r * 0.62f, 3.14159f, 6.28318f, 16);
            dl->PathStroke(col, 0, tk);
            dl->AddRectFilled({c.x - r * 0.74f, c.y + r * 0.06f},
                              {c.x - r * 0.42f, c.y + r * 0.64f}, col, s * 0.10f);
            dl->AddRectFilled({c.x + r * 0.42f, c.y + r * 0.06f},
                              {c.x + r * 0.74f, c.y + r * 0.64f}, col, s * 0.10f);
            break;
        }
        case IconId::kSpeaker: {
            dl->AddRect({c.x - r * 0.56f, c.y - r * 0.72f}, {c.x + r * 0.56f, c.y + r * 0.72f},
                        col, s * 0.12f, 0, tk);
            dl->AddCircleFilled({c.x, c.y - r * 0.36f}, r * 0.12f, col, 10);
            dl->AddCircle({c.x, c.y + r * 0.22f}, r * 0.30f, col, 16, tk);
            break;
        }
        case IconId::kMic: {
            dl->AddRect({c.x - r * 0.28f, c.y - r * 0.70f}, {c.x + r * 0.28f, c.y + r * 0.14f},
                        col, r * 0.28f, 0, tk);
            dl->PathArcTo({c.x, c.y + r * 0.04f}, r * 0.50f, 0.2f, 2.94f, 14);
            dl->PathStroke(col, 0, tk);
            dl->AddLine({c.x, c.y + r * 0.54f}, {c.x, c.y + r * 0.80f}, col, tk);
            dl->AddLine({c.x - r * 0.30f, c.y + r * 0.80f}, {c.x + r * 0.30f, c.y + r * 0.80f}, col, tk);
            break;
        }
        case IconId::kSliders: {
            for (int i = -1; i <= 1; ++i) {
                const float x = c.x + float(i) * r * 0.48f;
                dl->AddLine({x, c.y - r * 0.68f}, {x, c.y + r * 0.68f}, col, tk);
                const float ky = c.y + (i == 0 ? -r * 0.22f : r * 0.24f);
                dl->AddLine({x - r * 0.18f, ky}, {x + r * 0.18f, ky}, col, tk * 1.4f);
            }
            break;
        }
        case IconId::kMidiPort: {
            dl->AddRect({c.x - r * 0.68f, c.y - r * 0.52f}, {c.x + r * 0.68f, c.y + r * 0.52f},
                        col, s * 0.14f, 0, tk);
            dl->AddLine({c.x - r * 0.24f, c.y - r * 0.52f}, {c.x - r * 0.24f, c.y + r * 0.08f}, col, tk);
            dl->AddLine({c.x, c.y - r * 0.52f}, {c.x, c.y + r * 0.52f}, col, tk);
            dl->AddLine({c.x + r * 0.24f, c.y - r * 0.52f}, {c.x + r * 0.24f, c.y + r * 0.08f}, col, tk);
            break;
        }
        case IconId::kCombined: {
            dl->AddRect({c.x - r * 0.68f, c.y - r * 0.58f}, {c.x + r * 0.12f, c.y + r * 0.22f},
                        col, s * 0.14f, 0, tk);
            dl->AddRect({c.x - r * 0.12f, c.y - r * 0.22f}, {c.x + r * 0.68f, c.y + r * 0.58f},
                        col, s * 0.14f, 0, tk);
            break;
        }
        case IconId::kNvaHub: {
            ImVec2 top[4] = {
                {c.x, c.y - r * 0.66f},
                {c.x + r * 0.72f, c.y - r * 0.34f},
                {c.x, c.y - r * 0.02f},
                {c.x - r * 0.72f, c.y - r * 0.34f},
            };
            dl->AddPolyline(top, 4, col, ImDrawFlags_Closed, tk);
            ImVec2 mid[3] = {{c.x - r * 0.72f, c.y + r * 0.05f},
                             {c.x, c.y + r * 0.36f},
                             {c.x + r * 0.72f, c.y + r * 0.05f}};
            dl->AddPolyline(mid, 3, col, 0, tk);
            ImVec2 bot[3] = {{c.x - r * 0.72f, c.y + r * 0.36f},
                             {c.x, c.y + r * 0.67f},
                             {c.x + r * 0.72f, c.y + r * 0.36f}};
            dl->AddPolyline(bot, 3, col, 0, tk);
            break;
        }
        case IconId::kRadio: {
            dl->AddCircleFilled(c, r * 0.16f, col, 10);
            dl->PathArcTo(c, r * 0.42f, -0.78f, 0.78f, 10);
            dl->PathStroke(col, 0, tk);
            dl->PathArcTo(c, r * 0.42f, 2.36f, 3.92f, 10);
            dl->PathStroke(col, 0, tk);
            dl->PathArcTo(c, r * 0.70f, -0.78f, 0.78f, 12);
            dl->PathStroke(col, 0, tk);
            dl->PathArcTo(c, r * 0.70f, 2.36f, 3.92f, 12);
            dl->PathStroke(col, 0, tk);
            break;
        }
        case IconId::kMatrixGrid: {
            const float g = r * 0.62f;
            dl->AddRect({c.x - g, c.y - g}, {c.x + g, c.y + g}, col, s * 0.12f, 0, tk);
            dl->AddLine({c.x - g * 0.33f, c.y - g}, {c.x - g * 0.33f, c.y + g}, col, tk * 0.8f);
            dl->AddLine({c.x + g * 0.33f, c.y - g}, {c.x + g * 0.33f, c.y + g}, col, tk * 0.8f);
            dl->AddLine({c.x - g, c.y - g * 0.33f}, {c.x + g, c.y - g * 0.33f}, col, tk * 0.8f);
            dl->AddLine({c.x - g, c.y + g * 0.33f}, {c.x + g, c.y + g * 0.33f}, col, tk * 0.8f);
            break;
        }
        case IconId::kRefresh: {
            dl->PathArcTo(c, r * 0.58f, -2.6f, 1.9f, 18);
            dl->PathStroke(col, 0, tk);
            ImVec2 tip{c.x + std::cos(-2.6f) * r * 0.58f, c.y + std::sin(-2.6f) * r * 0.58f};
            dl->AddLine(tip, {tip.x + r * 0.30f, tip.y - r * 0.10f}, col, tk);
            dl->AddLine(tip, {tip.x + r * 0.06f, tip.y + r * 0.30f}, col, tk);
            break;
        }
        case IconId::kLinkChain: {
            dl->AddRect({c.x - r * 0.68f, c.y - r * 0.24f}, {c.x + r * 0.08f, c.y + r * 0.24f},
                        col, r * 0.24f, 0, tk);
            dl->AddRect({c.x - r * 0.08f, c.y - r * 0.24f}, {c.x + r * 0.68f, c.y + r * 0.24f},
                        col, r * 0.24f, 0, tk);
            break;
        }
        case IconId::kEditPencil: {
            dl->AddLine({c.x - r * 0.52f, c.y + r * 0.52f}, {c.x + r * 0.46f, c.y - r * 0.46f},
                        col, tk * 1.15f);
            dl->AddLine({c.x - r * 0.56f, c.y + r * 0.56f}, {c.x - r * 0.20f, c.y + r * 0.50f}, col, tk);
            dl->AddLine({c.x + r * 0.24f, c.y - r * 0.54f}, {c.x + r * 0.54f, c.y - r * 0.24f}, col, tk);
            break;
        }
        case IconId::kTrash: {
            dl->AddLine({c.x - r * 0.62f, c.y - r * 0.42f}, {c.x + r * 0.62f, c.y - r * 0.42f}, col, tk);
            dl->AddLine({c.x - r * 0.24f, c.y - r * 0.64f}, {c.x + r * 0.24f, c.y - r * 0.64f}, col, tk);
            dl->AddRect({c.x - r * 0.44f, c.y - r * 0.42f}, {c.x + r * 0.44f, c.y + r * 0.64f},
                        col, s * 0.08f, 0, tk);
            break;
        }
        case IconId::kCloseX: {
            const float d = r * 0.46f;
            dl->AddLine({c.x - d, c.y - d}, {c.x + d, c.y + d}, col, tk);
            dl->AddLine({c.x + d, c.y - d}, {c.x - d, c.y + d}, col, tk);
            break;
        }
        case IconId::kChevronRight: {
            ImVec2 pts[3] = {{c.x - r * 0.22f, c.y - r * 0.40f},
                             {c.x + r * 0.26f, c.y},
                             {c.x - r * 0.22f, c.y + r * 0.40f}};
            dl->AddPolyline(pts, 3, col, 0, tk);
            break;
        }
        case IconId::kChevronDown: {
            ImVec2 pts[3] = {{c.x - r * 0.40f, c.y - r * 0.20f},
                             {c.x, c.y + r * 0.26f},
                             {c.x + r * 0.40f, c.y - r * 0.20f}};
            dl->AddPolyline(pts, 3, col, 0, tk);
            break;
        }
        case IconId::kChevronUp: {
            ImVec2 pts[3] = {{c.x - r * 0.40f, c.y + r * 0.20f},
                             {c.x, c.y - r * 0.26f},
                             {c.x + r * 0.40f, c.y + r * 0.20f}};
            dl->AddPolyline(pts, 3, col, 0, tk);
            break;
        }
        case IconId::kShield: {
            ImVec2 pts6[6] = {
                {c.x, c.y - r * 0.72f},
                {c.x + r * 0.58f, c.y - r * 0.44f},
                {c.x + r * 0.52f, c.y + r * 0.20f},
                {c.x, c.y + r * 0.72f},
                {c.x - r * 0.52f, c.y + r * 0.20f},
                {c.x - r * 0.58f, c.y - r * 0.44f},
            };
            dl->AddPolyline(pts6, 6, col, ImDrawFlags_Closed, tk);
            break;
        }
        case IconId::kClock: {
            dl->AddCircle(c, r * 0.66f, col, 20, tk);
            dl->AddLine(c, {c.x, c.y - r * 0.36f}, col, tk);
            dl->AddLine(c, {c.x + r * 0.30f, c.y + r * 0.14f}, col, tk);
            break;
        }
        case IconId::kMoon: {
            dl->PathArcTo(c, r * 0.58f, 0.5f, 4.4f, 18);
            dl->PathStroke(col, 0, tk * 1.1f);
            dl->PathArcTo({c.x + r * 0.24f, c.y - r * 0.20f}, r * 0.44f, 1.2f, 3.8f, 14);
            dl->PathStroke(col, 0, tk * 1.0f);
            break;
        }
        case IconId::kSun: {
            dl->AddCircle(c, r * 0.34f, col, 16, tk);
            for (int i = 0; i < 8; ++i) {
                const float a = float(i) * 0.785398f;
                dl->AddLine({c.x + std::cos(a) * r * 0.50f, c.y + std::sin(a) * r * 0.50f},
                            {c.x + std::cos(a) * r * 0.74f, c.y + std::sin(a) * r * 0.74f}, col, tk);
            }
            break;
        }
        case IconId::kDotsMore: {
            for (int i = -1; i <= 1; ++i) {
                dl->AddCircleFilled({c.x + float(i) * r * 0.48f, c.y}, r * 0.14f, col, 8);
            }
            break;
        }
        case IconId::kAutoLayout: {
            const float g = r * 0.58f;
            const float b = r * 0.44f;
            dl->AddRect({c.x - g, c.y - g}, {c.x - g + b, c.y - g + b}, col, 2.0f, 0, tk);
            dl->AddRect({c.x + g - b, c.y - g}, {c.x + g, c.y - g + b}, col, 2.0f, 0, tk);
            dl->AddRect({c.x - g, c.y + g - b}, {c.x - g + b, c.y + g}, col, 2.0f, 0, tk);
            dl->AddRect({c.x + g - b, c.y + g - b}, {c.x + g, c.y + g}, col, 2.0f, 0, tk);
            break;
        }
        case IconId::kMenuLines: {
            dl->AddLine({c.x - r * 0.62f, c.y - r * 0.38f}, {c.x + r * 0.62f, c.y - r * 0.38f}, col, tk);
            dl->AddLine({c.x - r * 0.62f, c.y}, {c.x + r * 0.62f, c.y}, col, tk);
            dl->AddLine({c.x - r * 0.62f, c.y + r * 0.38f}, {c.x + r * 0.62f, c.y + r * 0.38f}, col, tk);
            break;
        }
        case IconId::kPlus: {
            dl->AddLine({c.x - r * 0.50f, c.y}, {c.x + r * 0.50f, c.y}, col, tk);
            dl->AddLine({c.x, c.y - r * 0.50f}, {c.x, c.y + r * 0.50f}, col, tk);
            break;
        }
        case IconId::kArrowRight: {
            dl->AddLine({c.x - r * 0.55f, c.y}, {c.x + r * 0.55f, c.y}, col, tk);
            dl->AddLine({c.x + r * 0.16f, c.y - r * 0.36f}, {c.x + r * 0.55f, c.y}, col, tk);
            dl->AddLine({c.x + r * 0.16f, c.y + r * 0.36f}, {c.x + r * 0.55f, c.y}, col, tk);
            break;
        }
        case IconId::kArrowLeft: {
            dl->AddLine({c.x + r * 0.55f, c.y}, {c.x - r * 0.55f, c.y}, col, tk);
            dl->AddLine({c.x - r * 0.16f, c.y - r * 0.36f}, {c.x - r * 0.55f, c.y}, col, tk);
            dl->AddLine({c.x - r * 0.16f, c.y + r * 0.36f}, {c.x - r * 0.55f, c.y}, col, tk);
            break;
        }
        case IconId::kHelp: {
            dl->AddCircle(c, r * 0.68f, col, 20, tk);
            dl->PathArcTo({c.x, c.y - r * 0.14f}, r * 0.22f, 3.14f, 6.28f + 0.5f, 10);
            dl->PathStroke(col, 0, tk);
            dl->AddLine({c.x, c.y + r * 0.08f}, {c.x, c.y + r * 0.22f}, col, tk);
            dl->AddCircleFilled({c.x, c.y + r * 0.42f}, r * 0.09f, col, 8);
            break;
        }
        case IconId::kStop: {
            dl->AddCircle(c, r * 0.68f, col, 20, tk);
            dl->AddRectFilled({c.x - r * 0.26f, c.y - r * 0.26f}, {c.x + r * 0.26f, c.y + r * 0.26f},
                              col, 2.0f);
            break;
        }
        case IconId::kVolume: {
            ImVec2 spk[6] = {
                {c.x - r * 0.62f, c.y - r * 0.22f}, {c.x - r * 0.28f, c.y - r * 0.22f},
                {c.x + r * 0.08f, c.y - r * 0.52f}, {c.x + r * 0.08f, c.y + r * 0.52f},
                {c.x - r * 0.28f, c.y + r * 0.22f}, {c.x - r * 0.62f, c.y + r * 0.22f},
            };
            dl->AddPolyline(spk, 6, col, ImDrawFlags_Closed, tk);
            dl->PathArcTo({c.x + r * 0.12f, c.y}, r * 0.36f, -0.75f, 0.75f, 10);
            dl->PathStroke(col, 0, tk);
            break;
        }
        case IconId::kMute: {
            ImVec2 spk[6] = {
                {c.x - r * 0.62f, c.y - r * 0.22f}, {c.x - r * 0.28f, c.y - r * 0.22f},
                {c.x + r * 0.04f, c.y - r * 0.52f}, {c.x + r * 0.04f, c.y + r * 0.52f},
                {c.x - r * 0.28f, c.y + r * 0.22f}, {c.x - r * 0.62f, c.y + r * 0.22f},
            };
            dl->AddPolyline(spk, 6, col, ImDrawFlags_Closed, tk);
            dl->AddLine({c.x + r * 0.24f, c.y - r * 0.26f}, {c.x + r * 0.66f, c.y + r * 0.26f}, col, tk);
            dl->AddLine({c.x + r * 0.66f, c.y - r * 0.26f}, {c.x + r * 0.24f, c.y + r * 0.26f}, col, tk);
            break;
        }
        case IconId::kCheck: {
            ImVec2 pts[3] = {{c.x - r * 0.46f, c.y + r * 0.02f},
                             {c.x - r * 0.10f, c.y + r * 0.40f},
                             {c.x + r * 0.52f, c.y - r * 0.36f}};
            dl->AddPolyline(pts, 3, col, 0, tk * 1.25f);
            break;
        }
        case IconId::kFx: {
            dl->PathArcTo({c.x - r * 0.26f, c.y}, r * 0.36f, 0.0f, 6.283f, 14);
            dl->PathStroke(col, 0, tk);
            dl->PathArcTo({c.x + r * 0.26f, c.y}, r * 0.36f, 0.0f, 6.283f, 14);
            dl->PathStroke(col, 0, tk);
            break;
        }
        case IconId::kWifi: {
            dl->AddCircleFilled({c.x, c.y + r * 0.44f}, r * 0.13f, col, 8);
            dl->PathArcTo({c.x, c.y + r * 0.44f}, r * 0.44f, 3.84f, 5.58f, 12);
            dl->PathStroke(col, 0, tk);
            dl->PathArcTo({c.x, c.y + r * 0.44f}, r * 0.78f, 3.84f, 5.58f, 14);
            dl->PathStroke(col, 0, tk);
            break;
        }
        case IconId::kServer: {
            dl->AddRect({c.x - r * 0.68f, c.y - r * 0.62f}, {c.x + r * 0.68f, c.y - r * 0.08f},
                        col, s * 0.10f, 0, tk);
            dl->AddRect({c.x - r * 0.68f, c.y + r * 0.08f}, {c.x + r * 0.68f, c.y + r * 0.62f},
                        col, s * 0.10f, 0, tk);
            dl->AddCircleFilled({c.x - r * 0.42f, c.y - r * 0.35f}, r * 0.09f, col, 8);
            dl->AddCircleFilled({c.x - r * 0.42f, c.y + r * 0.35f}, r * 0.09f, col, 8);
            break;
        }
        case IconId::kNone: break;
    }
}

}  // namespace cls::ui
