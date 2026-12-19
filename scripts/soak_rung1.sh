#!/usr/bin/env bash
# Rung 1 five-minute USB bulk soak gate.
# Requires: PS5_HOST (elf loader on 9021) and ADB_SERIAL (Wi-Fi adb to tablet).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/.cache/ps5audiobridge/ps5-payload-sdk}"
: "${PS5_HOST:?set PS5_HOST to the console IPv4 address}"
: "${ADB_SERIAL:?set ADB_SERIAL to the tablet adb serial}"
PS5_PORT="${PS5_PORT:-9021}"
SECONDS_TO_RUN="${SECONDS_TO_RUN:-300}"
OUT="${OUT:-$ROOT/build/rung1}"
mkdir -p "$OUT"

BIN="$ROOT/tablet/ps5disp_sink-aarch64"
ELF="$ROOT/ps5/ps5disp_bench.elf"
[ -f "$BIN" ] || { echo "missing $BIN"; exit 1; }
[ -f "$ELF" ] || { echo "missing $ELF"; exit 1; }

adb -s "$ADB_SERIAL" push "$BIN" /data/local/tmp/ps5disp_sink >/dev/null
adb -s "$ADB_SERIAL" shell "su -c 'chmod 755 /data/local/tmp/ps5disp_sink'"

echo "== starting tablet sink =="
adb -s "$ADB_SERIAL" shell "su -c 'rm -f /data/local/tmp/ps5disp_sink.log /data/local/tmp/ps5disp_sink.pid; nohup /data/local/tmp/ps5disp_sink > /data/local/tmp/ps5disp_sink.log 2>&1 < /dev/null & echo \$! > /data/local/tmp/ps5disp_sink.pid'"

sleep 1
for i in $(seq 1 30); do
  if adb -s "$ADB_SERIAL" shell "su -c 'grep -q \"UDC bound\" /data/local/tmp/ps5disp_sink.log'" >/dev/null 2>&1; then
    break
  fi
  sleep 0.5
done

echo "== running PS5 bench for ${SECONDS_TO_RUN}s =="
set +e
"$PS5_PAYLOAD_SDK/bin/prospero-deploy" -h "$PS5_HOST" -p "$PS5_PORT" "$ELF" \
  >"$OUT/bench.log" 2>&1
bench_rc=$?
set -e
cat "$OUT/bench.log"

sleep 1
echo "== stopping tablet sink =="
adb -s "$ADB_SERIAL" shell "su -c 'kill -INT \$(cat /data/local/tmp/ps5disp_sink.pid) 2>/dev/null || true'"
sleep 2
adb -s "$ADB_SERIAL" shell "su -c 'cat /data/local/tmp/ps5disp_sink.log'" >"$OUT/sink.log"
cat "$OUT/sink.log"

bench_pass=0
sink_pass=0
grep -q '^GATE role=bench pass=1' "$OUT/bench.log" && bench_pass=1
grep -q '^GATE role=sink pass=1' "$OUT/sink.log" && sink_pass=1

echo "bench_rc=$bench_rc bench_pass=$bench_pass sink_pass=$sink_pass"
if [ "$bench_rc" -eq 0 ] && [ "$bench_pass" -eq 1 ] && [ "$sink_pass" -eq 1 ]; then
  echo "RUNG1 PASS"
  exit 0
fi
echo "RUNG1 FAIL"
exit 1
