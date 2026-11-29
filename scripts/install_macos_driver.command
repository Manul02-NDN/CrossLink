#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CANDIDATES=(
  "$HERE/CrossLinkAudio.driver"
  "$HERE/../build/CrossLinkAudio.driver"
  "$HERE/../CrossLinkAudio.driver"
)

DRIVER_SRC=""
for c in "${CANDIDATES[@]}"; do
  if [ -d "$c" ] && [ -f "$c/Contents/MacOS/CrossLinkAudio" ]; then
    DRIVER_SRC="$c"
    break
  fi
done

if [ -z "$DRIVER_SRC" ]; then
  echo "[ERROR] CrossLinkAudio.driver not found. Build the project first:" >&2
  echo "  cmake --build build --parallel" >&2
  exit 1
fi

DEST="/Library/Audio/Plug-Ins/HAL/CrossLinkAudio.driver"
echo "Installing CrossLink Virtual 64ch CoreAudio HAL driver..."
echo "  Source: $DRIVER_SRC"
echo "  Target: $DEST"

sudo rm -rf "$DEST"
sudo cp -R "$DRIVER_SRC" "$DEST"
sudo chown -R root:wheel "$DEST"
sudo xattr -dr com.apple.quarantine "$DEST" 2>/dev/null || true
sudo codesign --force --deep --sign - "$DEST" 2>/dev/null || true

echo "Restarting CoreAudio daemon (coreaudiod)..."
sudo launchctl kickstart -kp system/com.apple.audio.coreaudiod 2>/dev/null || sudo killall -9 coreaudiod 2>/dev/null || true
sleep 2

if system_profiler SPAudioDataType 2>/dev/null | grep -q "CrossLink Virtual 64ch"; then
  echo "[OK] CrossLink Virtual 64ch (64 In / 64 Out) is active and visible to all DAWs!"
else
  echo "[WARN] Installed to $DEST. Re-open your DAW or Audio MIDI Setup to refresh devices."
fi
