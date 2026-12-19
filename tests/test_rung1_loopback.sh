#!/usr/bin/env bash
# Rung 1 end-to-end host USB wire simulator loopback test (64KB bulk + 100 RTT echoes + EOS).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SIM="$ROOT/tests/usb_wire_sim"
SINK="$ROOT/tablet/ps5disp_sink"
BENCH="$ROOT/ps5/ps5disp_bench-host"

TMP="$(mktemp -d)"
SIM_PID=""
SINK_PID=""
cleanup() {
  [ -n "$SINK_PID" ] && kill "$SINK_PID" 2>/dev/null || true
  [ -n "$SIM_PID" ] && kill "$SIM_PID" 2>/dev/null || true
  [ -n "$SINK_PID" ] && wait "$SINK_PID" 2>/dev/null || true
  [ -n "$SIM_PID" ] && wait "$SIM_PID" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

"$SIM" --ps5 "$TMP/ps5.sock" --tablet "$TMP/tab.sock" --ctrl "$TMP/ctrl.sock" &
SIM_PID=$!
sleep 0.15

"$SINK" --no-gadget --sim-usb "$TMP/tab.sock" --stop-on-eos --seconds 15 --quiet \
  >"$TMP/sink.log" 2>&1 &
SINK_PID=$!
sleep 0.15

"$BENCH" --sim-usb "$TMP/ps5.sock" --seconds 2 --rtt 100 --quiet \
  >"$TMP/bench.log" 2>&1
bench_rc=$?

wait "$SINK_PID"
sink_rc=$?
SINK_PID=""

echo "=== bench ==="
cat "$TMP/bench.log"
echo "=== sink ==="
cat "$TMP/sink.log"

[ "$bench_rc" -eq 0 ] || { echo "FAIL: bench_rc=$bench_rc"; exit 1; }
[ "$sink_rc" -eq 0 ] || { echo "FAIL: sink_rc=$sink_rc"; exit 1; }
grep -q '^GATE role=bench pass=1 .* rtt_ok=100 rtt_bad=0' "$TMP/bench.log" || {
  echo "FAIL: bench gate did not pass with 100/100 RTT"; exit 1;
}
grep -q '^GATE role=sink pass=1' "$TMP/sink.log" || {
  echo "FAIL: sink gate did not pass"; exit 1;
}
echo "RUNG 1 HOST LOOPBACK PASS"
