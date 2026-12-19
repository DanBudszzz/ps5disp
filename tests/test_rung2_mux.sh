#!/usr/bin/env bash
# Rung 2 end-to-end mux verification harness (ASan/UBSan host binaries + ZLP checker).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SIM="$ROOT/tests/usb_wire_sim"
PS5_MUX="$ROOT/ps5/ps5_usb_mux-host"
TAB_MUX="$ROOT/tablet/tablet_usb_mux"

TMP="$(mktemp -d)"
SIM_PID=""
PS5_PID=""
TAB_PID=""
cleanup() {
  for p in "$PS5_PID" "$TAB_PID" "$SIM_PID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  for p in "$PS5_PID" "$TAB_PID" "$SIM_PID"; do
    [ -n "$p" ] && wait "$p" 2>/dev/null || true
  done
  rm -rf "$TMP"
}
trap cleanup EXIT

TAB_OFFSET=1000   # tablet mux listens on 48984..49010
PS5_OFFSET=2000   # mock Sunshine servers listen on 49984..50010 (separate from tablet on loopback!)
HTTP_PORT=47910

"$SIM" --ps5 "$TMP/ps5.sock" --tablet "$TMP/tab.sock" --ctrl "$TMP/ctrl.sock" --check-zlp &
SIM_PID=$!
sleep 0.15

"$TAB_MUX" --no-gadget --sim-usb "$TMP/tab.sock" --port-offset "$TAB_OFFSET" \
  --http-port "$HTTP_PORT" --quiet >"$TMP/tab.log" 2>&1 &
TAB_PID=$!

"$PS5_MUX" --sim-usb "$TMP/ps5.sock" --port-offset "$PS5_OFFSET" \
  --target-host 127.0.0.1 --quiet >"$TMP/ps5.log" 2>&1 &
PS5_PID=$!
sleep 0.25

if ! python3 "$ROOT/tests/test_mux_e2e.py" "$TAB_OFFSET" "$PS5_OFFSET" "$TMP/ctrl.sock" "$HTTP_PORT"; then
  echo "=== tab.log ==="
  cat "$TMP/tab.log"
  echo "=== ps5.log ==="
  cat "$TMP/ps5.log"
  exit 1
fi
