#!/usr/bin/env bash
# Rung 1 TV-less / headless capture check helper.
# Captures the PS5 klog stream on port 3232 and flags the Avcap2 sink-loss
# stall status rc=0x81950009.  Run this, then perform the HDMI unplug and
# TV-less cold boot tests described in the task; stop with Ctrl-C.
set -euo pipefail

: "${PS5_HOST:?set PS5_HOST to the console IPv4 address}"
PS5_KLOG_PORT="${PS5_KLOG_PORT:-3232}"
OUT="${1:-ps5_klog_$(date +%Y%m%d_%H%M%S).log}"

echo "capturing klog from $PS5_HOST:$PS5_KLOG_PORT to $OUT (Ctrl-C to stop)"
socat -u "TCP:$PS5_HOST:$PS5_KLOG_PORT" - | tee "$OUT" |
  grep --line-buffered -E 'Avcap2|81950009|sink|hdmi' || true

echo "--- matches in $OUT ---"
grep -nE '81950009|Avcap2' "$OUT" || echo "no Avcap2 status lines captured"
