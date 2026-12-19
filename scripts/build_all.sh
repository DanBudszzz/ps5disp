#!/usr/bin/env bash
# Full build & offline verification judge:
# 1. Embed UI into tablet/ui_bundle.h
# 2. Build & run ASan/UBSan unit tests (protocol, CRC-32, mux, scheduler, USB & FFS descriptors)
# 3. Build host daemons + wire simulator (ASan/UBSan on mux binaries)
# 4. Run 6-scenario gadget guardian test, Rung 1 loopback test, and Rung 2 e2e mux test
# 5. Cross-build PS5 ELFs (prospero-clang) and Android aarch64 binaries (NDK r27)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/.cache/ps5audiobridge/ps5-payload-sdk}"

if [ ! -f "$PS5_PAYLOAD_SDK/toolchain/prospero.mk" ]; then
  echo "PS5_PAYLOAD_SDK not found at $PS5_PAYLOAD_SDK" >&2
  exit 1
fi

echo "== 1/6 embed offline operator UI =="
python3 "$ROOT/scripts/embed_ui.py"

echo "== 2/6 host unit tests & USB wire simulator (ASan/UBSan) =="
make -C "$ROOT/tests"

echo "== 3/6 host binaries (ASan/UBSan on mux) =="
make -C "$ROOT/tablet" ps5disp_sink
make -C "$ROOT/tablet" tablet_usb_mux ASAN=1
make -C "$ROOT/ps5" host ASAN=1

echo "== 4/6 guardian restore (6 scenarios) =="
bash "$ROOT/tests/test_gadget_restore.sh"

echo "== 5/6 Rung 1 loopback & Rung 2 mux e2e =="
bash "$ROOT/tests/test_rung1_loopback.sh"
bash "$ROOT/tests/test_rung2_mux.sh"

echo "== 6/6 cross-builds (Android NDK r27 aarch64 + PS5 prospero-clang) =="
make -C "$ROOT/tablet" android
make -C "$ROOT/ps5" ps5

echo "== all artifacts =="
ls -lh "$ROOT/ps5/ps5disp_bench.elf" \
       "$ROOT/ps5/ps5_usb_mux.elf" \
       "$ROOT/tablet/ps5disp_sink-aarch64" \
       "$ROOT/tablet/tablet_usb_mux-aarch64" \
       "$ROOT/tablet/ui_bundle.h"
echo "ALL OFFLINE BUILDS AND JUDGES PASSED"
