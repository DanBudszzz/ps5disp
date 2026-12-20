#!/usr/bin/env python3
"""Outside-judge glass-to-glass & silicon benchmark for ps5disp Path B."""

import argparse
import re
import statistics
import subprocess
import sys


def adb_sh(serial: str, cmd: str) -> str:
    full = ["adb"]
    if serial:
        full += ["-s", serial]
    full += ["shell", cmd]
    return subprocess.check_output(full, text=True, stderr=subprocess.STDOUT)


def pct(xs, p):
    if not xs:
        return 0.0
    s = sorted(xs)
    idx = min(len(s) - 1, int(len(s) * p / 100.0))
    return s[idx]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", default="192.168.1.14:37207")
    ap.add_argument("--log-lines", type=int, default=40)
    args = ap.parse_args()

    print(f"=== ps5disp Outside-Judge Audit ({args.serial}) ===")

    # 1. SurfaceFlinger BLAST HW VSYNC ground truth
    raw_sf = adb_sh(
        args.serial,
        "su -c 'L=$(dumpsys SurfaceFlinger --list | grep -i \"SurfaceView\" | "
        "grep -i \"ps5disp\" | grep BLAST | head -n 1 | "
        "sed \"s/^RequestedLayerState{//; s/ parentId=.*//\"); "
        "echo LAYER:$L; [ -n \"$L\" ] && dumpsys SurfaceFlinger --latency \"$L\"'",
    )
    sf_lines = [l.strip() for l in raw_sf.splitlines() if l.strip()]
    layer = sf_lines[0] if sf_lines else "LAYER:"
    print(f"\n[1] SurfaceFlinger HW VSYNC ({layer})")
    rows = []
    for l in sf_lines[2:]:
        parts = l.split()
        if len(parts) == 3 and all(p.isdigit() for p in parts):
            a, b, c = map(int, parts)
            if b > 0 and b < (1 << 62):
                rows.append((a, b, c))
    if len(rows) >= 10:
        sf_wait = [(b - a) / 1e6 for a, b, c in rows if b >= a]
        dt = [(rows[i][1] - rows[i - 1][1]) / 1e6 for i in range(1, len(rows))]
        dt_clean = [d for d in dt if d < 100.0]
        dev = [abs(d - 16.6667) for d in dt_clean]
        within_1ms = sum(1 for d in dev if d <= 1.0)
        print(
            f"  N={len(rows)} frames | SF queue->HW_VSYNC: "
            f"p50={pct(sf_wait, 50):.2f} ms  p95={pct(sf_wait, 95):.2f} ms  max={max(sf_wait):.2f} ms"
        )
        print(
            f"  HW_VSYNC interval: p50={pct(dt_clean, 50):.2f} ms  "
            f"p95_dev={pct(dev, 95):.2f} ms  max_dev={max(dev):.2f} ms  "
            f"within_±1ms={within_1ms}/{len(dt_clean)} ({100.0*within_1ms/max(1,len(dt_clean)):.1f}%)"
        )
    else:
        print(f"  (not enough frames: {len(rows)})")

    # 2. Logcat telemetry summary
    raw_log = adb_sh(args.serial, f"logcat -d -s Ps5DispDirect | grep 'fps |' | tail -n {args.log_lines}")
    pat = re.compile(
        r"(HEVC10|HEVC|H264)\s+(\d+x\d+)\s+\[([^\]]+)\]\s+\|\s+([\d.]+)\s+fps\s+\|\s+([\d.]+)\s+Mbps\s+\|"
        r"\s+dec=([\d.]+)/([\d.]+)\s+ms.*?\|\s+pace_p95=([\d.]+)\s+ms"
        r"(?:\s+\|\s+hold=([\d.]+)\s+ms)?"
        r"(?:\s+\|\s+fb=(\d+)\s+blit=([\d.]+)\s+ms)?"
        r"\s+\|\s+usb_rtt=([\d.]+)\s+ms"
        r".*?drops=(\d+)"
    )
    fps_l, mbps_l, davg_l, dp95_l, pp95_l, hold_l, blit_l, rtt_l, drops_l = [], [], [], [], [], [], [], [], []
    fb_mode = 0
    codec_str = ""
    for line in raw_log.splitlines():
        m = pat.search(line)
        if not m:
            continue
        codec_str = f"{m.group(1)} {m.group(2)} [{m.group(3)}]"
        fps_l.append(float(m.group(4)))
        mbps_l.append(float(m.group(5)))
        davg_l.append(float(m.group(6)))
        dp95_l.append(float(m.group(7)))
        pp95_l.append(float(m.group(8)))
        if m.group(9) is not None:
            hold_l.append(float(m.group(9)))
        if m.group(10) is not None:
            fb_mode = int(m.group(10))
        if m.group(11) is not None:
            blit_l.append(float(m.group(11)))
        rtt_l.append(float(m.group(12)))
        drops_l.append(int(m.group(13)))
    print(f"\n[2] Stream Telemetry (N={len(fps_l)} s) {codec_str}")
    if fps_l:
        print(f"  fps={statistics.median(fps_l):.2f} p50 ({min(fps_l):.1f}-{max(fps_l):.1f}) | mbps={statistics.mean(mbps_l):.2f} avg ({max(mbps_l):.2f} max)")
        print(f"  dec_avg: p50={pct(davg_l,50):.2f} ms  p95={pct(davg_l,95):.2f} ms  min={min(davg_l):.2f} ms")
        print(f"  dec_p95: p50={pct(dp95_l,50):.2f} ms  p95={pct(dp95_l,95):.2f} ms  max={max(dp95_l):.2f} ms")
        print(f"  usb_rtt: p50={pct(rtt_l,50):.2f} ms  p95={pct(rtt_l,95):.2f} ms  max={max(rtt_l):.2f} ms")
        hold_str = f" | hold_avg={pct(hold_l,50):.2f} ms" if hold_l else ""
        fb_str = f" | fb={fb_mode} blit_avg={pct(blit_l,50):.2f} ms" if blit_l else ""
        print(f"  pace_p95: p50={pct(pp95_l,50):.2f} ms  p95={pct(pp95_l,95):.2f} ms{hold_str}{fb_str} | drops={drops_l[0]}->{drops_l[-1]}")
        if fb_mode == 1 and blit_l:
            dec_p50 = pct(davg_l, 50)
            blit_p50 = pct(blit_l, 50)
            print(
                f"  Front-Buffer zero-queue (0 BLAST commits): au_rx->scanout_RAM = "
                f"{dec_p50 + blit_p50:.2f} ms (dec {dec_p50:.2f} + blit {blit_p50:.2f}) "
                f"+ ~4.17 ms avg 120Hz phase ≈ ~{dec_p50 + blit_p50 + 4.17:.2f} ms"
            )
        elif hold_l and len(rows) >= 10:
            sf_wait = [(b - a) / 1e6 for a, b, c in rows if b >= a]
            hold_p50 = pct(hold_l, 50)
            sf_p50 = pct(sf_wait, 50)
            dec_p50 = pct(davg_l, 50)
            if hold_p50 < 0.05:
                print(
                    f"  TOTAL tablet glass (au_rx->HW_VSYNC): {sf_p50:.2f} ms p50 "
                    f"(dec {dec_p50:.2f} + post_dec_SF {max(0.0, sf_p50 - dec_p50):.2f} ms)"
                )
            else:
                print(
                    f"  TOTAL tablet glass (au_rx->HW_VSYNC): ~{dec_p50 + hold_p50 + sf_p50:.2f} ms p50 "
                    f"(dec {dec_p50:.2f} + hold {hold_p50:.2f} + SF {sf_p50:.2f} ms)"
                )
    else:
        print("  (no streaming logcat samples)")

    # 3. Silicon verification
    raw_si = adb_sh(
        args.serial,
        "su -c '"
        "echo \"tcp_low_latency=$(cat /proc/sys/net/ipv4/tcp_low_latency 2>/dev/null)\"; "
        "echo \"cpu4_min_freq=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_min_freq 2>/dev/null) "
        "cur=$(cat /sys/devices/system/cpu/cpu4/cpufreq/scaling_cur_freq 2>/dev/null)\"; "
        "echo \"cpu0_min_freq=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq 2>/dev/null) "
        "cur=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq 2>/dev/null)\"; "
        "echo \"msm_irqbalance: $(ps -A -o pid,s,name | grep msm_irqbalance || echo missing)\"; "
        "for p in $(pidof ps5disp_direct_daemon); do "
        "echo \"daemon $p: $(chrt -p $p | tr \"\\n\" \" \") | $(taskset -p $p)\"; done; "
        "for name in dwc3 msm-vidc; do "
        "irq=$(grep \"$name\" /proc/interrupts | head -n 1 | awk -F: \"{print \\$1}\" | tr -d \" \"); "
        "[ -n \"$irq\" ] && echo \"irq $irq ($name): aff=$(cat /proc/irq/$irq/smp_affinity) eff=$(cat /proc/irq/$irq/effective_affinity_list)\"; done; "
        "ps -AT -o pid,tid,psr,pcy,rtprio,ni,name | grep -iE \"ps5-|irq/.*dwc3|irq/.*vidc|media.hwcodec\" | head -n 30'",
    )
    print("\n[3] Silicon & Scheduler Audit")
    print(raw_si.rstrip())


if __name__ == "__main__":
    sys.exit(main() or 0)
