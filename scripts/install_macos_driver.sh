#!/bin/bash
# CrossLink Virtual Audio (HAL plug-in) — controlled installer for macOS.
#
# Never runs automatically. It:
#   1. refuses to continue while a DAW / audio host is running (a coreaudiod restart would interrupt it);
#   2. backs up any previous CrossLinkAudio.driver from /Library/Audio/Plug-Ins/HAL;
#   3. copies the new bundle, fixes ownership, verifies the code signature;
#   4. restarts coreaudiod ONLY after an explicit typed confirmation (or --restart-coreaudiod), otherwise tells
#      the user to log out / reboot to load it.
# HAL plug-ins load from /Library/Audio/Plug-Ins/HAL (not /Library/Audio/Plug-Ins/Drivers).
#
# usage: sudo scripts/install_macos_driver.sh [path/to/CrossLinkAudio.driver] [--restart-coreaudiod] [--force-daw-check-off]
set -euo pipefail

SRC=""
RESTART=0
SKIP_DAW=0
for a in "$@"; do
    case "$a" in
        --restart-coreaudiod) RESTART=1 ;;
        --force-daw-check-off) SKIP_DAW=1 ;;
        *) SRC="$a" ;;
    esac
done
HERE="$(cd "$(dirname "$0")/.." && pwd)"
[ -z "$SRC" ] && SRC="$HERE/build-mac/CrossLinkAudio.driver"
DST_DIR="/Library/Audio/Plug-Ins/HAL"
DST="$DST_DIR/CrossLinkAudio.driver"
BACKUP_DIR="/Library/Audio/Plug-Ins/CrossLink-backups"

[ -d "$SRC" ] || { echo "ERROR: bundle not found: $SRC (build it: cmake --build build-mac --target CrossLinkAudio)"; exit 2; }
[ "$(id -u)" -eq 0 ] || { echo "ERROR: run with sudo (writes to $DST_DIR)"; exit 2; }

# 1. audio applications that a coreaudiod restart would interrupt
DAWS=("REAPER" "Logic Pro X" "Logic Pro" "MainStage" "Ableton Live" "Live" "Pro Tools" "Cubase" "Nuendo" "Studio One"
      "Bitwig Studio" "Reason" "Digital Performer" "Ardour" "Audition" "GarageBand" "OBS" "Final Cut Pro" "Audio Hijack"
      "Loopback" "zoom.us" "Microsoft Teams" "CrossLink Studio" "crosslink_node")
if [ "$SKIP_DAW" -eq 0 ]; then
    RUNNING=()
    for d in "${DAWS[@]}"; do
        if pgrep -xq "$d"; then RUNNING+=("$d"); fi
    done
    if [ "${#RUNNING[@]}" -gt 0 ]; then
        echo "REFUSED: audio applications are running: ${RUNNING[*]}"
        echo "Close them first (a coreaudiod restart would interrupt their audio), then run this script again."
        exit 3
    fi
fi

# 2. backup
if [ -d "$DST" ]; then
    mkdir -p "$BACKUP_DIR"
    TS="$(date +%Y%m%d-%H%M%S)"
    ditto "$DST" "$BACKUP_DIR/CrossLinkAudio.driver.$TS"
    echo "backup: $BACKUP_DIR/CrossLinkAudio.driver.$TS"
fi

# 3. install
rm -rf "$DST.new"
ditto "$SRC" "$DST.new"
chown -R root:wheel "$DST.new"
chmod -R go-w "$DST.new"
codesign --verify --verbose=1 "$DST.new"
rm -rf "$DST"
mv "$DST.new" "$DST"
echo "installed: $DST ($(defaults read "$DST/Contents/Info.plist" CFBundleIdentifier) $(defaults read "$DST/Contents/Info.plist" CFBundleShortVersionString))"

# 4. load
if [ "$RESTART" -eq 0 ]; then
    printf "Restart coreaudiod now to load the driver? All audio stops for ~2 s. Type RESTART to confirm: "
    read -r ANSWER || ANSWER=""
    [ "$ANSWER" = "RESTART" ] && RESTART=1
fi
if [ "$RESTART" -eq 1 ]; then
    launchctl kickstart -k system/com.apple.audio.coreaudiod
    sleep 2
    system_profiler SPAudioDataType 2>/dev/null | grep -A2 "CrossLink" || echo "note: device list not refreshed yet; check Audio MIDI Setup"
else
    echo "not restarted: the driver loads at the next login / reboot (or run: sudo launchctl kickstart -k system/com.apple.audio.coreaudiod)"
fi
