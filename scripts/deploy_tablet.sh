#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
: "${ADB_SERIAL:?set ADB_SERIAL to the tablet adb serial (Wi-Fi ADB)}"
BIN="${1:-$ROOT/tablet/ps5disp_sink-aarch64}"

if [ ! -f "$BIN" ]; then
  echo "daemon not found: $BIN (run scripts/build_rung1.sh first)" >&2
  exit 1
fi

adb -s "$ADB_SERIAL" push "$BIN" /data/local/tmp/ps5disp_sink
adb -s "$ADB_SERIAL" shell "su -c 'chmod 755 /data/local/tmp/ps5disp_sink'"
echo "installed /data/local/tmp/ps5disp_sink on $ADB_SERIAL"
