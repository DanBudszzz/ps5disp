#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/.cache/ps5audiobridge/ps5-payload-sdk}"

if [ ! -f "$PS5_PAYLOAD_SDK/toolchain/prospero.mk" ]; then
  echo "PS5_PAYLOAD_SDK not found at $PS5_PAYLOAD_SDK" >&2
  exit 1
fi

echo "== host protocol, mux, scheduler & FunctionFS descriptor tests (ASan/UBSan) =="
make -C "$ROOT/tests"
echo "== tablet daemon (host) =="
make -C "$ROOT/tablet" ps5disp_sink
echo "== PS5 bench (host sim) =="
make -C "$ROOT/ps5" host ASAN=1
echo "== gadget guardian/restore 6-scenario host test =="
bash "$ROOT/tests/test_gadget_restore.sh"
echo "== Rung 1 host wire-sim loopback test =="
bash "$ROOT/tests/test_rung1_loopback.sh"
echo "== tablet daemon (Android aarch64) =="
make -C "$ROOT/tablet" ps5disp_sink-aarch64
echo "== PS5 payload =="
make -C "$ROOT/ps5" ps5disp_bench.elf

echo "== Rung 1 artifacts =="
ls -l "$ROOT/ps5/ps5disp_bench.elf" \
      "$ROOT/tablet/ps5disp_sink" \
      "$ROOT/tablet/ps5disp_sink-aarch64"
