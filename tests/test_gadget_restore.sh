#!/usr/bin/env bash
# Host-side test for configfs cleanup and the crash-safe guardian restore path.
# FunctionFS mount itself is expected to fail without gadget hardware; the
# test verifies that the gadget tree and UDC binding are still restored.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/tablet/ps5disp_sink"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

G="$TMP/g1"
MP="$TMP/mnt"
BINDIR="$TMP/bin"
mkdir -p "$G/configs/b.1" "$G/functions" "$MP" "$BINDIR"

ln -s ../../functions/ffs.adb "$G/configs/b.1/function0"
printf 'a600000.dwc3\n' > "$G/UDC"

# Simulate stale state left behind by an earlier crashed run.
mkdir "$G/functions/ffs.ps5disp"
ln -s ../../functions/ffs.ps5disp "$G/configs/b.1/function1"

cat > "$BINDIR/setprop" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >> "$TMP/setprop.log"
exit 0
EOF
chmod +x "$BINDIR/setprop"

cat > "$BINDIR/getprop" <<'EOF'
#!/bin/sh
exit 1
EOF
chmod +x "$BINDIR/getprop"

fail=0
check() {
  if ! eval "$1"; then
    echo "FAIL: $2" >&2
    fail=1
  fi
}

set +e
PATH="$BINDIR:$PATH" PS5DISP_FFS_MOUNT="$MP" \
  "$BIN" --root "$G" --service fake-hal --seconds 1 >"$TMP/out.log" 2>&1
set -e
cat "$TMP/out.log"

check '[ -L "$G/configs/b.1/function0" ]' "function0 (ffs.adb) link preserved"
check '[ ! -e "$G/configs/b.1/function1" ] && [ ! -L "$G/configs/b.1/function1" ]' \
  "stale function1 link removed"
check '[ ! -d "$G/functions/ffs.ps5disp" ]' "ffs.ps5disp function directory removed"
check '[ -s "$G/UDC" ]' "UDC binding restored"
check 'grep -q "ctl.stop fake-hal" "$TMP/setprop.log"' "HAL was paused"
check 'grep -q "ctl.start fake-hal" "$TMP/setprop.log"' "HAL was restarted"

if [ "$fail" -ne 0 ]; then
  exit 1
fi
echo "gadget guardian/restore host test passed"
