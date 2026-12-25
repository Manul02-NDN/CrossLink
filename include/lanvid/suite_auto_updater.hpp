/*
 * LanVid & CrossLink Studio Suite Auto-Updater Core (suite_auto_updater.hpp)
 * Copyright (c) 2026 LanVid Project. Licensed under the MIT License.
 *
 * Clean-room C++20 module shared across all Suite v3.6.0 desktop apps:
 *   - Background silent check (4s startup delay; offline LAN -> silent IDLE, 0 error popups)
 *   - Cryptographic Ed25519 verification of suite_release.manifest (LVSMNF01)
 *   - Byte-exact SHA-256 verification of downloaded installer (auto-deletes file on tamper!)
 *   - Quiet Show Mode (suppresses non-modal banner & blocks restart during ON AIR / REC / Stream / TALK)
 *   - Preferences persistence (updater_prefs.json: auto_check_enabled, skipped_version)
 *   - Silent upgrade with /LAUNCH_APP="<exe>" relaunch on Windows, installer on macOS, pkexec on Linux
 */
#ifndef LANVID_SUITE_AUTO_UPDATER_HPP
#define LANVID_SUITE_AUTO_UPDATER_HPP

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace chrono::crypto {
bool from_hex(std::string_view hex, uint8_t *out, size_t expected_len) noexcept;
std::string to_hex(const uint8_t *data, size_t len);
bool sha256_file(const char *path, std::array<uint8_t, 32> &out_digest) noexcept;
bool ed25519_verify_detached(const uint8_t pk[32], const uint8_t *msg, size_t msg_len, const uint8_t sig[64]) noexcept;
}

namespace lanvid::updater {

inline constexpr const char *kSuiteVersionDefault = "3.6.0";
inline constexpr const char *kDefaultSuiteManifestUrl =
    "https://github.com/Manul02-NDN/lanvid/releases/latest/download/suite_release.manifest";
inline constexpr const char *kDefaultSuiteDownloadBase =
    "https://github.com/Manul02-NDN/lanvid/releases/latest/download/";
inline constexpr const char *kTrustedSuitePubkeyHex =
    "86b60f9f3256642964578aa613a9a82d5b7d1e217f6334ba941af8d4f48b2f8f";

enum class UpdateState : uint8_t {
    Idle = 0,
    CheckingSilent,
    UpdateAvailable,
    Downloading,
    Verifying,
    ReadyToInstall,
    ErrorTamperDetected,
    ErrorBlockedQuietMode
};

struct ArtifactEntry {
    std::string filename;
    uint64_t    size = 0u;
    std::string sha256;
};

struct SuiteManifest {
    std::string   suite_version;
    uint64_t      build_timestamp = 0u;
    std::string   signer_pubkey;
    ArtifactEntry windows_x64;
    ArtifactEntry macos_arm64_pkg;
    ArtifactEntry linux_x64_run;
    ArtifactEntry android_apk;
};

struct UpdaterStatus {
    UpdateState state              = UpdateState::Idle;
    bool        auto_check_enabled = true;
    bool        update_available   = false;
    bool        ed25519_verified   = false;
    bool        session_dismissed  = false;
    int         progress_pct       = 0;
    std::string current_version;
    std::string latest_version;
    std::string skipped_version;
    std::string status_text;

    bool prompt_visible(bool quiet_show_mode) const noexcept {
        if (quiet_show_mode) return false;
        if (!update_available || !ed25519_verified) return false;
        if (session_dismissed) return false;
        if (!skipped_version.empty() && skipped_version == latest_version) return false;
        return true;
    }
};

inline int semver_compare(std::string_view a, std::string_view b) noexcept {
    auto parse3 = [](std::string_view s) -> std::array<int, 3> {
        std::array<int, 3> v{0, 0, 0};
        if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.remove_prefix(1);
        int idx = 0;
        for (size_t i = 0; i < s.size() && idx < 3; ++i) {
            char c = s[i];
            if (c >= '0' && c <= '9') v[idx] = v[idx] * 10 + (c - '0');
            else if (c == '.') ++idx;
            else break;
        }
        return v;
    };
    const auto va = parse3(a), vb = parse3(b);
    for (int i = 0; i < 3; ++i) {
        if (va[i] != vb[i]) return (va[i] > vb[i]) ? 1 : -1;
    }
    return 0;
}

inline bool json_str(std::string_view js, const char *key, std::string &out) {
    const std::string pat = std::string("\"") + key + "\":\"";
    size_t p = js.find(pat);
    if (p == std::string_view::npos) return false;
    p += pat.size();
    const size_t e = js.find('"', p);
    if (e == std::string_view::npos) return false;
    out.assign(js.substr(p, e - p));
    return true;
}

inline bool json_u64(std::string_view js, const char *key, uint64_t &out) {
    const std::string pat = std::string("\"") + key + "\":";
    size_t p = js.find(pat);
    if (p == std::string_view::npos) return false;
    p += pat.size();
    while (p < js.size() && (js[p] == ' ' || js[p] == '\t')) ++p;
    if (p >= js.size() || js[p] < '0' || js[p] > '9') return false;
    out = std::strtoull(js.data() + p, nullptr, 10);
    return true;
}

inline void parse_artifact_obj(std::string_view js, const char *art_key, ArtifactEntry &out) {
    const std::string pat = std::string("\"") + art_key + "\":{";
    size_t p = js.find(pat);
    if (p == std::string_view::npos) return;
    size_t e = js.find('}', p + pat.size());
    if (e == std::string_view::npos) return;
    std::string_view sub = js.substr(p, e - p + 1u);
    json_str(sub, "filename", out.filename);
    json_u64(sub, "size", out.size);
    json_str(sub, "sha256", out.sha256);
}

inline bool parse_and_verify_suite_manifest(std::string_view raw_json,
                                            const uint8_t trusted_pubkey[32],
                                            SuiteManifest &out,
                                            std::string &err_out) {
    out = SuiteManifest{};
    const std::string_view sig_marker = ",\"ed25519_sig_hex\":\"";
    const size_t sp = raw_json.rfind(sig_marker);
    if (sp == std::string_view::npos) { err_out = "MANIFEST_MISSING_SIGNATURE"; return false; }
    const size_t hex_s = sp + sig_marker.size();
    const size_t hex_e = raw_json.find('"', hex_s);
    if (hex_e == std::string_view::npos || (hex_e - hex_s) != 128u) { err_out = "MANIFEST_BAD_SIG_HEX"; return false; }

    uint8_t sig[64]{};
    if (!chrono::crypto::from_hex(raw_json.substr(hex_s, 128u), sig, sizeof(sig))) {
        err_out = "MANIFEST_BAD_SIG_HEX";
        return false;
    }
    std::string core(raw_json.substr(0u, sp));
    core.push_back('}');
    std::string msg = std::string("LVSMNF01") + core;
    if (!chrono::crypto::ed25519_verify_detached(trusted_pubkey,
            reinterpret_cast<const uint8_t *>(msg.data()), msg.size(), sig)) {
        err_out = "MANIFEST_ED25519_INVALID";
        return false;
    }

    if (!json_str(core, "suite_version", out.suite_version) || out.suite_version.empty()) {
        err_out = "MANIFEST_MISSING_VERSION";
        return false;
    }
    (void)json_u64(core, "build_timestamp", out.build_timestamp);
    (void)json_str(core, "signer_pubkey", out.signer_pubkey);
    parse_artifact_obj(core, "windows_x64", out.windows_x64);
    parse_artifact_obj(core, "macos_arm64_pkg", out.macos_arm64_pkg);
    parse_artifact_obj(core, "linux_x64_run", out.linux_x64_run);
    parse_artifact_obj(core, "android_apk", out.android_apk);
    return true;
}

class SuiteAutoUpdater {
public:
    SuiteAutoUpdater(std::string app_exe_name,
                     std::string current_ver = kSuiteVersionDefault,
                     std::string prefs_path = "")
        : app_exe_(std::move(app_exe_name)),
          prefs_path_(prefs_path.empty() ? default_prefs_path() : std::move(prefs_path)) {
        st_.current_version = std::move(current_ver);
        (void)chrono::crypto::from_hex(kTrustedSuitePubkeyHex, pubkey_, sizeof(pubkey_));
        load_prefs();
    }

    static std::string default_prefs_path() {
#if defined(_WIN32)
        const char *ap = std::getenv("APPDATA");
        return std::string(ap ? ap : ".") + "\\LanVidSuite\\updater_prefs.json";
#else
        const char *hm = std::getenv("HOME");
        return std::string(hm ? hm : ".") + "/.lanvid_updater_prefs.json";
#endif
    }

    void set_trusted_pubkey(const uint8_t pk[32]) noexcept {
        std::lock_guard<std::mutex> lk(m_);
        std::memcpy(pubkey_, pk, 32u);
    }

    void set_manifest_url(const std::string &url) {
        std::lock_guard<std::mutex> lk(m_);
        manifest_url_ = url;
    }

    void load_prefs() {
        std::lock_guard<std::mutex> lk(m_);
        std::ifstream f(prefs_path_, std::ios::binary);
        if (!f) return;
        std::ostringstream ss; ss << f.rdbuf();
        const std::string raw = ss.str();
        if (raw.find("\"auto_check_enabled\":false") != std::string::npos) st_.auto_check_enabled = false;
        else if (raw.find("\"auto_check_enabled\":true") != std::string::npos) st_.auto_check_enabled = true;
        (void)json_str(raw, "skipped_version", st_.skipped_version);
    }

    bool save_prefs() const {
        std::lock_guard<std::mutex> lk(m_);
        return save_prefs_locked();
    }

    /* Processes fetched manifest (used by both live HTTPS fetch and offline/unit tests) */
    bool evaluate_manifest(bool fetch_ok, std::string_view raw_json, bool manual_trigger = false) {
        std::lock_guard<std::mutex> lk(m_);
        if (!fetch_ok || raw_json.empty()) {
            /* Quiet offline LAN: never show popup or error on background check */
            st_.state = UpdateState::Idle;
            st_.update_available = false;
            st_.status_text = manual_trigger ? "Offline (no internet access)" : "";
            return false;
        }
        SuiteManifest mf{};
        std::string err;
        if (!parse_and_verify_suite_manifest(raw_json, pubkey_, mf, err)) {
            st_.state = UpdateState::ErrorTamperDetected;
            st_.ed25519_verified = false;
            st_.update_available = false;
            st_.status_text = err;
            return false;
        }
        manifest_ = mf;
        st_.ed25519_verified = true;
        st_.latest_version = mf.suite_version;
        if (semver_compare(mf.suite_version, st_.current_version) > 0) {
            st_.update_available = true;
            st_.state = UpdateState::UpdateAvailable;
            if (manual_trigger || (!last_seen_ver_.empty() && last_seen_ver_ != mf.suite_version)) {
                st_.session_dismissed = false;
            }
            last_seen_ver_ = mf.suite_version;
            st_.status_text = "Update v" + mf.suite_version + " available (Ed25519 verified)";
        } else {
            st_.update_available = false;
            st_.state = UpdateState::Idle;
            st_.status_text = manual_trigger ? ("Up to date (v" + st_.current_version + ")") : "";
        }
        return true;
    }

    void dismiss_later() {
        std::lock_guard<std::mutex> lk(m_);
        st_.session_dismissed = true;
    }

    void skip_version(const std::string &ver = "") {
        std::lock_guard<std::mutex> lk(m_);
        st_.skipped_version = ver.empty() ? st_.latest_version : ver;
        (void)save_prefs_locked();
    }

    void set_auto_check(bool en) {
        std::lock_guard<std::mutex> lk(m_);
        st_.auto_check_enabled = en;
        (void)save_prefs_locked();
    }

    /* Verifies downloaded installer file SHA-256; immediately deletes file on tamper! */
    bool verify_downloaded_package(const std::string &file_path, const std::string &expected_sha256) {
        std::array<uint8_t, 32> digest{};
        if (!chrono::crypto::sha256_file(file_path.c_str(), digest)) {
            std::remove(file_path.c_str());
            std::lock_guard<std::mutex> lk(m_);
            st_.state = UpdateState::ErrorTamperDetected;
            st_.status_text = "ERROR_TAMPER_DETECTED (unreadable file)";
            return false;
        }
        const std::string got = chrono::crypto::to_hex(digest.data(), 32u);
        if (got != expected_sha256) {
            std::remove(file_path.c_str());
            std::lock_guard<std::mutex> lk(m_);
            st_.state = UpdateState::ErrorTamperDetected;
            st_.status_text = "ERROR_TAMPER_DETECTED (SHA-256 mismatch, file deleted)";
            return false;
        }
        std::lock_guard<std::mutex> lk(m_);
        st_.state = UpdateState::ReadyToInstall;
        st_.status_text = "Verified SHA-256 + Ed25519";
        return true;
    }

    /* Live HTTPS fetch using native system curl (Win10/11 curl.exe, macOS /usr/bin/curl, Linux curl) */
    bool check_online_sync(bool manual_trigger = false) {
        std::string url;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!manual_trigger && !st_.auto_check_enabled) return false;
            st_.state = UpdateState::CheckingSilent;
            url = manifest_url_;
        }
        std::string tmp_path;
#if defined(_WIN32)
        char tdir[MAX_PATH]{};
        GetTempPathA(MAX_PATH, tdir);
        tmp_path = std::string(tdir) + "lanvid_suite_manifest.json";
        std::string cmd = "curl.exe -fsSL --connect-timeout 4 --max-time 8 -o \"" + tmp_path + "\" \"" + url + "\" >NUL 2>&1";
#else
        tmp_path = "/tmp/lanvid_suite_manifest.json";
        std::string cmd = "curl -fsSL --connect-timeout 4 --max-time 8 -o \"" + tmp_path + "\" \"" + url + "\" >/dev/null 2>&1";
#endif
        const int rc = std::system(cmd.c_str());
        std::string raw;
        if (rc == 0) {
            std::ifstream f(tmp_path, std::ios::binary);
            if (f) { std::ostringstream ss; ss << f.rdbuf(); raw = ss.str(); }
        }
        std::remove(tmp_path.c_str());
        return evaluate_manifest(rc == 0 && !raw.empty(), raw, manual_trigger);
    }

    void start_background_check_async(int delay_sec = 4) {
        std::thread([this, delay_sec]() {
            for (int i = 0; i < delay_sec; ++i) {
#if defined(_WIN32)
                Sleep(1000);
#else
                ::sleep(1);
#endif
            }
            (void)check_online_sync(false);
        }).detach();
    }

    bool can_install_now(bool quiet_show_mode) {
        if (quiet_show_mode) {
            std::lock_guard<std::mutex> lk(m_);
            st_.state = UpdateState::ErrorBlockedQuietMode;
            st_.status_text = "Quiet Show Mode active (finish ON AIR / Recording first)";
            return false;
        }
        return true;
    }

    UpdaterStatus status() const {
        std::lock_guard<std::mutex> lk(m_);
        return st_;
    }

    SuiteManifest manifest() const {
        std::lock_guard<std::mutex> lk(m_);
        return manifest_;
    }

private:
    bool save_prefs_locked() const {
        const size_t sep = prefs_path_.find_last_of("/\\");
        if (sep != std::string::npos) {
            const std::string dir = prefs_path_.substr(0u, sep);
#if defined(_WIN32)
            CreateDirectoryA(dir.c_str(), nullptr);
#else
            ::mkdir(dir.c_str(), 0700);
#endif
        }
        const std::string tmp = prefs_path_ + ".tmp";
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << "{\"auto_check_enabled\":" << (st_.auto_check_enabled ? "true" : "false")
          << ",\"skipped_version\":\"" << st_.skipped_version << "\"}\n";
        f.close();
        std::remove(prefs_path_.c_str());
        return std::rename(tmp.c_str(), prefs_path_.c_str()) == 0;
    }

    std::string        app_exe_;
    std::string        prefs_path_;
    std::string        manifest_url_ = kDefaultSuiteManifestUrl;
    mutable std::mutex m_;
    uint8_t            pubkey_[32]{};
    UpdaterStatus      st_{};
    SuiteManifest      manifest_{};
    std::string        last_seen_ver_;
};

} /* namespace lanvid::updater */
#endif /* LANVID_SUITE_AUTO_UPDATER_HPP */
