#!/usr/bin/env bash
# Build the ESP-Hosted co-processor firmware for the on-board ESP32-C6, at the
# same esp_hosted version the P4 host build uses (read from dependencies.lock).
#
# Output: build/c6-firmware/c6-firmware.bin — copy it to the SD card as
# /spectrum/c6-firmware.bin and boot the P4; components/net_mgr/src/cp_ota.c
# pushes it to the C6 over SDIO and renames the file to .done/.failed.
#
# One-time setup (IDF python env + C6 toolchain under ~/.espressif):
#   cd ~/.platformio/packages/framework-espidf && ./install.sh esp32c6
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/c6-firmware"
SRC="$ROOT/managed_components/espressif__esp_hosted/examples/wifi/sta/cp"

VER=$(awk '/^  espressif\/esp_hosted:/{f=1} f&&/^    version:/{print $2; exit}' "$ROOT/dependencies.lock")
[ -n "$VER" ] || { echo "esp_hosted version not found in dependencies.lock" >&2; exit 1; }
[ -d "$SRC" ] || { echo "$SRC missing — run 'pio run' once to fetch components" >&2; exit 1; }
echo "Building C6 co-processor firmware for esp_hosted $VER"

# Build outside managed_components/ (PlatformIO repopulates that tree).
WORK="$OUT/src"
rm -rf "$WORK"; mkdir -p "$WORK"
cp -R "$SRC/." "$WORK/"
sed -i '' "s/version: '\*'/version: '==$VER'/" "$WORK/main/idf_component.yml"

export IDF_PATH="$HOME/.platformio/packages/framework-espidf"
# shellcheck disable=SC1091
. "$IDF_PATH/export.sh" >/dev/null
cd "$WORK"
idf.py set-target esp32c6   # a separate project — never run this in the repo root
idf.py build

cp build/eh_cp_wifi_sta.bin "$OUT/c6-firmware.bin"
ls -l "$OUT/c6-firmware.bin"
