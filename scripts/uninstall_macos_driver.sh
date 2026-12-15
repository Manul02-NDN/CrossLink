#!/bin/bash
# CrossLink Virtual Audio — controlled uninstaller (same DAW check and confirmation rules as the installer).
# usage: sudo scripts/uninstall_macos_driver.sh [--restore-latest-backup] [--restart-coreaudiod]
set -euo pipefail
DST="/Library/Audio/Plug-Ins/HAL/CrossLinkAudio.driver"
BACKUP_DIR="/Library/Audio/Plug-Ins/CrossLink-backups"
RESTORE=0; RESTART=0
for a in "$@"; do
    case "$a" in --restore-latest-backup) RESTORE=1 ;; --restart-coreaudiod) RESTART=1 ;; esac
done
[ "$(id -u)" -eq 0 ] || { echo "ERROR: run with sudo"; exit 2; }
DAWS=("REAPER" "Logic Pro X" "Logic Pro" "MainStage" "Ableton Live" "Live" "Pro Tools" "Cubase" "Nuendo" "Studio One"
      "Bitwig Studio" "Reason" "Digital Performer" "Ardour" "Audition" "GarageBand" "OBS" "Final Cut Pro" "Audio Hijack"
      "Loopback" "zoom.us" "Microsoft Teams" "CrossLink Studio" "crosslink_node")
RUNNING=()
for d in "${DAWS[@]}"; do pgrep -xq "$d" && RUNNING+=("$d"); done
if [ "${#RUNNING[@]}" -gt 0 ]; then echo "REFUSED: audio applications are running: ${RUNNING[*]}"; exit 3; fi
if [ -d "$DST" ]; then
    mkdir -p "$BACKUP_DIR"
    ditto "$DST" "$BACKUP_DIR/CrossLinkAudio.driver.removed.$(date +%Y%m%d-%H%M%S)"
    rm -rf "$DST"
    echo "removed: $DST (copy kept in $BACKUP_DIR)"
else
    echo "not installed: $DST"
fi
if [ "$RESTORE" -eq 1 ]; then
    LATEST="$(ls -1dt "$BACKUP_DIR"/CrossLinkAudio.driver.2* 2>/dev/null | head -1 || true)"
    if [ -n "$LATEST" ]; then ditto "$LATEST" "$DST"; chown -R root:wheel "$DST"; echo "restored: $LATEST"; else echo "no backup to restore"; fi
fi
if [ "$RESTART" -eq 0 ]; then
    printf "Restart coreaudiod now? Type RESTART to confirm: "
    read -r ANSWER || ANSWER=""
    [ "$ANSWER" = "RESTART" ] && RESTART=1
fi
[ "$RESTART" -eq 1 ] && launchctl kickstart -k system/com.apple.audio.coreaudiod || echo "takes effect at the next login / reboot"
