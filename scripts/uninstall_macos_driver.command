#!/usr/bin/env bash
set -euo pipefail

DEST="/Library/Audio/Plug-Ins/HAL/CrossLinkAudio.driver"
echo "Removing CrossLink Virtual 64ch CoreAudio HAL driver ($DEST)..."
sudo rm -rf "$DEST"
sudo launchctl kickstart -kp system/com.apple.audio.coreaudiod 2>/dev/null || sudo killall -9 coreaudiod 2>/dev/null || true
echo "[OK] CrossLinkAudio.driver removed."
