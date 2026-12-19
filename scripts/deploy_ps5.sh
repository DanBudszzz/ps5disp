#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/.cache/ps5audiobridge/ps5-payload-sdk}"

: "${PS5_HOST:?set PS5_HOST to the console IPv4 address}"
PS5_PORT="${PS5_PORT:-9021}"
ELF="${1:-$ROOT/ps5/ps5disp_bench.elf}"

if [ ! -f "$ELF" ]; then
  echo "payload not found: $ELF (run scripts/build_rung1.sh first)" >&2
  exit 1
fi

exec "$PS5_PAYLOAD_SDK/bin/prospero-deploy" -h "$PS5_HOST" -p "$PS5_PORT" "$ELF"
