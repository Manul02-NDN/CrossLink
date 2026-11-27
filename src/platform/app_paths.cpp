#include "platform/app_paths.hpp"

#include <cstdlib>

#if defined(_WIN32)
#include <windows.h>
#include <shlobj.h>
#endif

namespace cls {

std::filesystem::path get_config_dir() {
    std::filesystem::path base;
#if defined(_WIN32)
    PWSTR appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)) && appdata) {
        base = std::filesystem::path(appdata) / "CrossLinkController";
        CoTaskMemFree(appdata);
    } else if (const char* env = std::getenv("APPDATA"); env && *env) {
        base = std::filesystem::path(env) / "CrossLinkController";
    } else {
        base = std::filesystem::temp_directory_path() / "CrossLinkController";
    }
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) {
        base = std::filesystem::path(home) / "Library" / "Application Support" / "CrossLinkController";
    } else {
        base = std::filesystem::temp_directory_path() / "CrossLinkController";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        base = std::filesystem::path(xdg) / "crosslink-controller";
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        base = std::filesystem::path(home) / ".config" / "crosslink-controller";
    } else {
        base = std::filesystem::temp_directory_path() / "crosslink-controller";
    }
#endif
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    return base;
}

std::filesystem::path get_default_state_path() {
    return get_config_dir() / "state.json";
}

std::vector<std::string> get_ui_font_candidates() {
    std::vector<std::string> paths;
#if defined(__APPLE__)
    paths = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/Library/Fonts/Arial Unicode.ttf",
    };
#elif defined(_WIN32)
    paths = {
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "C:/Windows/Fonts/tahoma.ttf",
    };
#else
    paths = {
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
    };
#endif
    return paths;
}

std::vector<std::string> get_ui_bold_font_candidates() {
    std::vector<std::string> paths;
#if defined(__APPLE__)
    paths = {
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/SFNS.ttf",
    };
#elif defined(_WIN32)
    paths = {
        "C:/Windows/Fonts/segoeuib.ttf",
        "C:/Windows/Fonts/arialbd.ttf",
    };
#else
    paths = {
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    };
#endif
    return paths;
}

std::vector<std::string> get_mono_font_candidates() {
    std::vector<std::string> paths;
#if defined(__APPLE__)
    paths = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
    };
#elif defined(_WIN32)
    paths = {
        "C:/Windows/Fonts/consola.ttf",
        "C:/Windows/Fonts/lucon.ttf",
    };
#else
    paths = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
    };
#endif
    return paths;
}

std::string local_host_badge() {
#if defined(__APPLE__)
    return "Цей Mac";
#elif defined(_WIN32)
    return "Цей ПК";
#else
    return "Цей хост";
#endif
}

}  // namespace cls
