#!/usr/bin/env bash
# DualSense Bluetooth low-latency interop tuner for rooted Android tablets.
# Adds DualSense Wireless Controller + detected OUI to Android's writable
# /data/misc/bluedroid/interop_database_dynamic.conf to disable sniff mode,
# force zero HID latency, and set SSR max latency = 0x0000.
#
# Usage:
#   scripts/bt_dualsense_lowlat.sh --apply      [--serial HOST:PORT]
#   scripts/bt_dualsense_lowlat.sh --status     [--serial HOST:PORT]
#   scripts/bt_dualsense_lowlat.sh --restore    [--serial HOST:PORT]
#   scripts/bt_dualsense_lowlat.sh --measure-hz [--serial HOST:PORT]
set -euo pipefail

SERIAL="192.168.1.14:37207"
MODE=""
CONF="/data/misc/bluedroid/interop_database_dynamic.conf"
BAK="${CONF}.ps5disp.bak"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --apply|--status|--restore|--measure-hz) MODE="$1"; shift ;;
    --serial) SERIAL="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

[[ -n "$MODE" ]] || { echo "Specify one of: --apply --status --restore --measure-hz" >&2; exit 2; }
ADB=(adb -s "$SERIAL")

case "$MODE" in
  --status)
    "${ADB[@]}" shell "su -c '
      echo \"=== File ===\"
      ls -lZ $CONF $BAK 2>/dev/null || true
      echo \"=== DualSense Entries ===\"
      grep -n -C 1 -iE \"INTEROP_DISABLE_SNIFF|INTEROP_HID_PREF_CONN_ZERO_LATENCY|INTEROP_HID_HOST_LIMIT_SNIFF_INTERVAL|INTEROP_UPDATE_HID_SSR_MAX_LAT|DualSense|9c:54:1c\" $CONF 2>/dev/null || echo \"(none)\"
      echo \"=== hidraw0 ===\"
      cat /sys/class/hidraw/hidraw0/device/uevent 2>/dev/null || echo \"(no hidraw0)\"
    '"
    ;;

  --apply)
    "${ADB[@]}" shell "su -c '
      set -eu
      OUI=\"\"
      if [ -r /sys/class/hidraw/hidraw0/device/uevent ]; then
        MAC=\$(grep \"^HID_UNIQ=\" /sys/class/hidraw/hidraw0/device/uevent | cut -d= -f2 | tr A-Z a-z)
        if [ -n \"\$MAC\" ]; then
          OUI=\$(echo \"\$MAC\" | cut -d: -f1-3)
        fi
      fi
      if [ -z \"\$OUI\" ]; then
        MAC=\$(grep -B 3 \"Name = DualSense Wireless Controller\" /data/misc/bluedroid/bt_config.conf 2>/dev/null | grep \"^\\[\" | head -n 1 | tr -d \"[]\" | tr A-Z a-z || true)
        [ -n \"\$MAC\" ] && OUI=\$(echo \"\$MAC\" | cut -d: -f1-3)
      fi
      [ -n \"\$OUI\" ] || OUI=\"9c:54:1c\"
      echo \"Detected DualSense OUI: \$OUI\"

      if [ ! -f $BAK ]; then
        cp -a $CONF $BAK
        echo \"Backed up original to $BAK\"
      fi

      TMP=/data/local/tmp/interop_dyn_ps5disp.conf
      cp -a $BAK \"\$TMP\"
      cat >>\"\$TMP\" <<EOF

# --- ps5disp DualSense low-latency tuning ---
[INTEROP_DISABLE_SNIFF]
DualSense Wireless Controller = Name_Based
\${OUI} = Address_Based

[INTEROP_HID_PREF_CONN_ZERO_LATENCY]
DualSense Wireless Controller = Name_Based
\${OUI} = Address_Based

[INTEROP_HID_HOST_LIMIT_SNIFF_INTERVAL]
DualSense Wireless Controller = Name_Based
\${OUI} = Address_Based

[INTEROP_UPDATE_HID_SSR_MAX_LAT]
\${OUI}-0x0000 = SSR_Max_Lat_Based
EOF
      cp \"\$TMP\" $CONF
      rm -f \"\$TMP\"
      chown bluetooth:bluetooth $CONF
      chmod 660 $CONF
      command -v restorecon >/dev/null 2>&1 && restorecon $CONF || true
      echo \"Applied DualSense low-latency interop entries to $CONF\"
      ls -lZ $CONF
      echo \"NOTE: Toggle Bluetooth OFF/ON once (or reconnect DualSense) for changes to take effect.\"
    '"
    ;;

  --restore)
    "${ADB[@]}" shell "su -c '
      if [ -f $BAK ]; then
        cp -a $BAK $CONF
        chown bluetooth:bluetooth $CONF
        chmod 660 $CONF
        command -v restorecon >/dev/null 2>&1 && restorecon $CONF || true
        echo \"Restored $CONF from $BAK\"
      else
        echo \"No backup found at $BAK\"
      fi
    '"
    ;;

  --measure-hz)
    "${ADB[@]}" shell "su -c '
      LOG=/data/local/tmp/ps5disp_direct_daemon.log
      A=\$(grep \"hid_tx=\" \"\$LOG\" 2>/dev/null | tail -n 1 | sed \"s/.*hid_tx=//\" | tr -cd 0-9 || echo 0)
      T0=\$(date +%s%N)
      sleep 3
      B=\$(grep \"hid_tx=\" \"\$LOG\" 2>/dev/null | tail -n 1 | sed \"s/.*hid_tx=//\" | tr -cd 0-9 || echo 0)
      T1=\$(date +%s%N)
      awk -v a=\"\$A\" -v b=\"\$B\" -v t0=\"\$T0\" -v t1=\"\$T1\" \"BEGIN { dt=(t1-t0)/1e9; d=b-a; printf \\\"hid_tx: %d -> %d (+%d in %.2fs = %.1f Hz)\\n\\\", a, b, d, dt, (dt>0?d/dt:0) }\"
    '"
    ;;
esac
