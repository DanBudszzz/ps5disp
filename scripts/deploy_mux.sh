#!/usr/bin/env bash
# Deploy Rung 2 bidirectional USB mux to both Redmi Pad Pro (adb) and PS5 (9021).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/.cache/ps5audiobridge/ps5-payload-sdk}"
: "${ADB_SERIAL:?set ADB_SERIAL to the tablet adb serial (Wi-Fi ADB)}"
: "${PS5_HOST:?set PS5_HOST to the PS5 IPv4 address}"
PS5_PORT="${PS5_PORT:-9021}"

TAB_BIN="$ROOT/tablet/tablet_usb_mux-aarch64"
PS5_ELF="$ROOT/ps5/ps5_usb_mux.elf"
[ -f "$TAB_BIN" ] || { echo "missing $TAB_BIN (run scripts/build_all.sh first)" >&2; exit 1; }
[ -f "$PS5_ELF" ] || { echo "missing $PS5_ELF (run scripts/build_all.sh first)" >&2; exit 1; }

adb -s "$ADB_SERIAL" push "$TAB_BIN" /data/local/tmp/tablet_usb_mux
adb -s "$ADB_SERIAL" push "$ROOT/scripts/tablet_launch.sh" /data/local/tmp/ps5disp_launch.sh
adb -s "$ADB_SERIAL" shell "su -c 'chmod 755 /data/local/tmp/tablet_usb_mux /data/local/tmp/ps5disp_launch.sh'"
echo "installed /data/local/tmp/tablet_usb_mux and /data/local/tmp/ps5disp_launch.sh on $ADB_SERIAL"

echo "deploying $PS5_ELF to $PS5_HOST:$PS5_PORT ..."
exec "$PS5_PAYLOAD_SDK/bin/prospero-deploy" -h "$PS5_HOST" -p "$PS5_PORT" "$PS5_ELF"
