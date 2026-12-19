#!/usr/bin/env bash
# Host-side adversarial test suite for configfs cleanup, dummy_udc filtering,
# foreign function preservation, guardian SIGINT forwarding, worker SIGKILL
# recovery, and single-instance flock locking.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/tablet/ps5disp_sink"
SIM="$ROOT/tests/usb_wire_sim"

TMP="$(mktemp -d)"
SIM_PID=""
cleanup() {
  if [ -n "$SIM_PID" ]; then
    kill "$SIM_PID" 2>/dev/null || true
    wait "$SIM_PID" 2>/dev/null || true
  fi
  rm -rf "$TMP"
}
trap cleanup EXIT

fail=0
check() {
  if ! eval "$1"; then
    echo "FAIL: $2" >&2
    fail=1
  fi
}

make_fake_env() {
  local dir="$1"
  mkdir -p "$dir/g1/configs/b.1" "$dir/g1/functions" "$dir/mnt" "$dir/bin" "$dir/udc"
  ln -s ../../functions/ffs.adb "$dir/g1/configs/b.1/function0"
  cat > "$dir/bin/setprop" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >> "$dir/setprop.log"
exit 0
EOF
  chmod +x "$dir/bin/setprop"
  cat > "$dir/bin/getprop" <<'EOF'
#!/bin/sh
case "$1" in
  vendor.usb.controller) echo "a600000.dwc3"; exit 0;;
  *) exit 1;;
esac
EOF
  chmod +x "$dir/bin/getprop"
}

echo "-- scenario 1: stale ffs.ps5disp cleanup + mount failure restore --"
S1="$TMP/s1"
make_fake_env "$S1"
printf 'a600000.dwc3\n' > "$S1/g1/UDC"
mkdir "$S1/g1/functions/ffs.ps5disp"
ln -s ../../functions/ffs.ps5disp "$S1/g1/configs/b.1/function1"

set +e
PATH="$S1/bin:$PATH" PS5DISP_FFS_MOUNT="$S1/mnt" \
  "$BIN" --root "$S1/g1" --service fake-hal --seconds 1 >"$S1/out.log" 2>&1
set -e
check '[ -L "$S1/g1/configs/b.1/function0" ]' "s1: function0 (ffs.adb) preserved"
check '[ ! -e "$S1/g1/configs/b.1/function1" ] && [ ! -L "$S1/g1/configs/b.1/function1" ]' "s1: stale function1 removed"
check '[ ! -d "$S1/g1/functions/ffs.ps5disp" ]' "s1: ffs.ps5disp dir removed"
check 'grep -qx "a600000.dwc3" "$S1/g1/UDC"' "s1: UDC restored"
check 'grep -q "ctl.stop fake-hal" "$S1/setprop.log"' "s1: HAL stopped"
check 'grep -q "ctl.start fake-hal" "$S1/setprop.log"' "s1: HAL restarted"

echo "-- scenario 2: foreign function1 (mtp.gs0) preserved while stale ps5disp function2 removed --"
S2="$TMP/s2"
make_fake_env "$S2"
printf 'a600000.dwc3\n' > "$S2/g1/UDC"
ln -s ../../functions/mtp.gs0 "$S2/g1/configs/b.1/function1"
mkdir "$S2/g1/functions/ffs.ps5disp"
ln -s ../../functions/ffs.ps5disp "$S2/g1/configs/b.1/function2"

set +e
PATH="$S2/bin:$PATH" PS5DISP_FFS_MOUNT="$S2/mnt" \
  "$BIN" --root "$S2/g1" --service fake-hal --seconds 1 >"$S2/out.log" 2>&1
set -e
check '[ -L "$S2/g1/configs/b.1/function0" ]' "s2: function0 preserved"
check '[ -L "$S2/g1/configs/b.1/function1" ]' "s2: foreign function1 (mtp.gs0) preserved"
check '[ ! -L "$S2/g1/configs/b.1/function2" ]' "s2: stale ps5disp function2 removed"
check '[ ! -d "$S2/g1/functions/ffs.ps5disp" ]' "s2: ffs.ps5disp removed"

echo "-- scenario 3: empty UDC + dummy_udc.0 skipped in favor of vendor.usb.controller --"
S3="$TMP/s3"
make_fake_env "$S3"
: > "$S3/g1/UDC"
touch "$S3/udc/dummy_udc.0"
set +e
PATH="$S3/bin:$PATH" PS5DISP_FFS_MOUNT="$S3/mnt" PS5DISP_SYS_UDC_DIR="$S3/udc" \
  "$BIN" --root "$S3/g1" --service fake-hal --seconds 1 >"$S3/out.log" 2>&1
set -e
check 'grep -qx "a600000.dwc3" "$S3/g1/UDC"' "s3: dummy_udc ignored, a600000.dwc3 bound"
check '! grep -q "bound to dummy_udc" "$S3/out.log"' "s3: never bound dummy_udc"

# Start wire sim for scenarios 4, 5, 6 (keeps worker alive waiting on sim-usb).
"$SIM" --ps5 "$TMP/ps5.sock" --tablet "$TMP/tab.sock" --ctrl "$TMP/ctrl.sock" &
SIM_PID=$!
sleep 0.2

echo "-- scenario 4: SIGINT to guardian cleanly stops worker and restores gadget in <2s --"
S4="$TMP/s4"
make_fake_env "$S4"
printf 'a600000.dwc3\n' > "$S4/g1/UDC"
PATH="$S4/bin:$PATH" PS5DISP_FFS_MOUNT="$S4/mnt" \
  "$BIN" --root "$S4/g1" --service fake-hal --sim-usb "$TMP/tab.sock" --seconds 30 >"$S4/out.log" 2>&1 &
GPID=$!
for _ in $(seq 1 30); do
  grep -q "created" "$S4/out.log" 2>/dev/null && break
  sleep 0.05
done
t0=$(date +%s%N)
kill -INT "$GPID"
wait "$GPID" 2>/dev/null || true
t1=$(date +%s%N)
dt_ms=$(( (t1 - t0) / 1000000 ))
echo "s4: guardian SIGINT shutdown took ${dt_ms}ms"
check '[ "$dt_ms" -lt 2000 ]' "s4: SIGINT cleanup < 2000ms"
check 'grep -q "gadget restored" "$S4/out.log"' "s4: gadget restored logged"
check 'grep -qx "a600000.dwc3" "$S4/g1/UDC"' "s4: UDC restored after SIGINT"

echo "-- scenario 5: SIGKILL to worker still restores gadget via guardian --"
S5="$TMP/s5"
make_fake_env "$S5"
printf 'a600000.dwc3\n' > "$S5/g1/UDC"
PATH="$S5/bin:$PATH" PS5DISP_FFS_MOUNT="$S5/mnt" \
  "$BIN" --root "$S5/g1" --service fake-hal --sim-usb "$TMP/tab.sock" --seconds 30 >"$S5/out.log" 2>&1 &
GPID=$!
WPID=""
for _ in $(seq 1 40); do
  WPID="$(pgrep -P "$GPID" 2>/dev/null | head -n1 || true)"
  if [ -n "$WPID" ] && grep -q "created" "$S5/out.log" 2>/dev/null; then break; fi
  sleep 0.05
done
check '[ -n "$WPID" ]' "s5: found worker child pid"
if [ -n "$WPID" ]; then
  kill -KILL "$WPID"
fi
wait "$GPID" 2>/dev/null || true
check 'grep -q "gadget restored" "$S5/out.log"' "s5: guardian restored after worker SIGKILL"
check 'grep -qx "a600000.dwc3" "$S5/g1/UDC"' "s5: UDC restored after worker SIGKILL"

echo "-- scenario 6: concurrent second instance rejected via flock --"
S6="$TMP/s6"
make_fake_env "$S6"
printf 'a600000.dwc3\n' > "$S6/g1/UDC"
PATH="$S6/bin:$PATH" PS5DISP_FFS_MOUNT="$S6/mnt" \
  "$BIN" --root "$S6/g1" --service fake-hal --sim-usb "$TMP/tab.sock" --seconds 30 >"$S6/out1.log" 2>&1 &
G1=$!
for _ in $(seq 1 30); do
  [ -f "$S6/g1/.ps5disp.lock" ] && break
  sleep 0.05
done
sleep 0.1
set +e
PATH="$S6/bin:$PATH" PS5DISP_FFS_MOUNT="$S6/mnt" \
  "$BIN" --root "$S6/g1" --service fake-hal --sim-usb "$TMP/tab.sock" --seconds 1 >"$S6/out2.log" 2>&1
rc2=$?
set -e
kill -INT "$G1" 2>/dev/null || true
wait "$G1" 2>/dev/null || true
check '[ "$rc2" -ne 0 ]' "s6: second instance exited non-zero"
check 'grep -q "another ps5disp instance holds" "$S6/out2.log"' "s6: lock contention reported"

if [ "$fail" -ne 0 ]; then
  exit 1
fi
echo "all 6 gadget guardian/restore scenarios passed"
