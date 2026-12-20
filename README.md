# ps5disp — PS5 USB-C portable display bridge

Turn a rooted Android USB-C tablet into a **zero-Wi-Fi, single-cable portable PS5 monitor**: video, audio, and controller input tunneled over the PS5's front USB-C port using a custom Linux FunctionFS + AIO vendor interface (`FF:55:01`) on the tablet and a raw FreeBSD `ugen` async bulk host on the PS5.

> **Status: Real PS5 Gates 1, 2 (TV-less 1080p60 HEVC), 3 (Wi-Fi-OFF Moonlight + Artemis live stream), and 4 (UDC unbind/rebind) ALL PASS on PS5 (`192.168.1.10`, FW `11.60`) ↔ Redmi Pad Pro (`2405CRPFDG`).**
> Gate 1 (5-min `ugen` bulk soak) passes at **`357.72` / `357.71 Mbps`** (`13.41 GB`, `204,692` frames, `0` drops/CRC/errors, `200/200` RTT `p50=345 µs`, `p95=496 µs`, `max=812 µs`, clean gadget restore). Gate 2 (TV-less HDMI unplugged) passes at `1080p60 HEVC` with **no `rc=0x81950009` stall**. Gate 3 streams live over `127.0.0.1` with **Wi-Fi OFF** on both Moonlight `v12.2` (`54–61.6 Mbps H.264`, `1–2 ms` RTT) and **Artemis `v20.2.6`** (`HEVC 1080p60`, `1–2 ms` network RTT / `1 ms` variance, `20.7 ms` PS5 host, `9.83 ms` Snapdragon 7s Gen 2 decode, `0` steady-state recoveries). Gate 4 electrical UDC disconnect/rebind recovered automatically in **`1,249 ms`**.
> **Path A verdict:** Confirmed winner (`ps5disp` USB-C is only `1–2 ms` / `4%` of pipeline latency). Optional physical follow-ups: 240 fps optical glass-to-glass capture and a physical cable-pull sanity check.
>
> **Engineering handoff & full runbook:** See **[HANDOFF.md](HANDOFF.md)** for prerequisites, wire protocols, CLI flags, HTTP/SSE API reference, interactive `sim-usb` demo commands, physical tablet ↔ Linux USB-C test steps, PS5 go/no-go checklist, known real-hardware pitfalls, and emergency gadget recovery.

---

## Architecture

```
 PS5 (USB Host)                                      Tablet (USB Device / Gadget)
┌──────────────────────────┐                      ┌──────────────────────────────┐
│ ps5_usb_mux.elf          │                      │ tablet_usb_mux               │
│  ├─ ProsperoSunshine     │   ep1 Bulk OUT 64KB  │  ├─ TCP/UDP fan-out          │
│  │   127.0.0.1:479xx     │ ◄─────────────────── │  │   127.0.0.1:479xx         │
│  ├─ 4-lane priority TXQ  │   ZLP-safe batches   │  ├─ FunctionFS ffs.ps5disp   │
│  └─ ugen USB_FS_* async  │   ep2 Bulk IN  64KB  │  │   Linux AIO + eventfd     │
│     ep_out=0x01          │ ───────────────────► │  ├─ Offline UI (127.0.0.1:   │
│     ep_in=0x82           │                      │  │   47900, embedded HTML/JS)  │
│                          │                      │  └─ Moonlight (127.0.0.1)    │
└──────────────────────────┘                      └──────────────────────────────┘
          front USB-C, USB 2.0 High-Speed (~280–340 Mbps bulk ceiling)
```

- **Path A (primary full-featured bridge, Rung 2):** `ProsperoSunshine` runs on the PS5 at `127.0.0.1` (`TCP 47984, 47989, 48010`; `UDP 47998, 47999, 48000, 48002, 48010`). `ps5_usb_mux.elf` and `tablet_usb_mux` multiplex those flows across two bulk endpoints with strict 4-lane priority scheduling and ZLP-avoidance framing. Moonlight/Artemis on the tablet connects to `127.0.0.1` with Wi-Fi completely OFF, including DualSense/gamepad input forwarding.
- **Path B v4 / `v0.7.0` (zero-Sunshine direct display + integrated kernel `hidraw0` DualSense adapter, `direct/`):** `ps5_direct_disp.elf` runs standby-first (reporting PS5 FW & profiles via `DIRECT_OP_HOST_INFO`) and binds a native virtual DualSense directly onto the chosen PS5 user profile via `libSceMbus` (`bind_rc=0`, zero profile prompt) — either alongside `Avcap2` Annex-B HEVC/H.264 + 48 kHz stereo `float32` PCM (`int16` `AAudio`) OR standalone in **`Pad Adapter`** mode (`DIRECT_CTRL_PAD_ONLY`). Inside `ps5disp_direct_daemon`, `dualsense_hidraw.c` reads raw DualSense BT/USB reports directly from `/dev/hidraw0` (`<0.3 ms` tablet hop, bypassing Android InputDispatcher), locks DualSense gamepad + touchpad `evdev` nodes with a unified `EVIOCGRAB` on `event11` + `event13` while active (fixing the touchpad-as-mouse bug and stopping Android from stealing the physical PS button), drives **IMU-proven slider-scaled rumble (`0–100%`)** over raw BT `0x31` 2-byte header with `COMPATIBLE_VIBRATION2` (`b1=(seq<<4)|0x02, b2=0x02, b40=0x04` — proven with DualSense 6-axis IMU + kernel `kprobe` on FW `0x010f0000` where Android `5.10.246`'s 3-byte `hid-playstation.c` header produced zero vibration and v1 `b40=0x00` jammed motors ON) with `1000 ms` stale watchdog, `DIRECT_DCFG_FLAG_TEST_RUMBLE` `240 ms` pulse, RGB lightbar via kernel `leds` sysfs, and **clean opt-in adaptive triggers (`L2`/`R2`)** (`valid_flag0 = 0x04/0x08` only). Opt-in **Zero-Queue `ASurfaceControl` Atomic HWC Overlay (`Mode B`)** replaces `EGL_SINGLE_BUFFER` (which collided with Qualcomm `SDE Rot-inl-1` UBWC compression during the `0.598 ms` Video-Mode VBLANK) — passing `MediaCodec → AImageReader (maxImages=10)` `AHardwareBuffer`s straight to `SDE Rot-inl-1` (`Y_CBCR_420_VENUS_UBWC`, `AImage_deleteAsync` non-blocking release, `0.35–0.56 ms` commit, `0%` UBWC artifacts, `0%` tearing, full HDR10, `enqueued=120/acquired=119`, `0` mid-stream drops up to `74.05 Mbps`). Default `Direct Native BLAST` (`fb=0`) now uses exact centered 16:9 `SurfaceView` layout (`Dst(80,0,1520,2560)` on `1600x2560` panel, eliminating the +11% vertical stretch). Note: toggle tablet Bluetooth OFF→ON once after running `scripts/bt_dualsense_lowlat.sh` to jump DualSense BT polling from `62 Hz` to `~250 Hz`.

---

## What was fixed & built

### Rung 1 hardware-blocker fixes
1. **FunctionFS async I/O (`tablet/ffs_aio.h/.c`):** Replaced broken `poll()` directly on `ep1` (Linux `f_fs.c` has no `.poll` for data endpoints) with direct Linux AIO syscalls (`__NR_io_setup`, `__NR_io_submit`, `__NR_io_getevents`, `__NR_io_cancel`, `__NR_io_destroy`) + `IOCB_FLAG_RESFD` + `eventfd`. Zero `libaio` dependency.
2. **Guardian signal deadlock (`tablet/ffs_gadget.c`):** The parent guardian now catches `SIGINT/SIGTERM/SIGHUP` (without `SA_RESTART`), forwards them to the worker, escalates to `SIGKILL` after 3 s if needed, holds a single-instance `flock`, and always restores gadget state (`30 ms` verified shutdown on SIGINT).
3. **Configfs & UDC hardening (`tablet/ffs_gadget.c`):** Dynamically allocates the lowest free `function0..function15` slot (never collides with `mtp.gs0` or `ffs.adb`), removes only symlinks targeting `ffs.ps5disp`, ignores `dummy_udc*` in favor of `<root>/UDC` → `vendor.usb.controller` → `/sys/class/udc`, retries `rmdir` on `EBUSY`, holds a best-effort `/sys/power/wake_lock`, and uses explicit little-endian FunctionFS V2 descriptors (`bMaxBurst=15` for SS).
4. **PS5 endpoint direction bit & Orbis fallback (`ps5/ps5_usb.h/.c`):** Preserves full `bEndpointAddress` (`0x82` with bit 7 `0x80`) when calling `USB_FS_OPEN`, detaches/claims interface and disables USB autosuspend (`USB_POWER_MODE_ON`, warning non-fatally if unsupported), tracks opened slots separately during cleanup, and adds automatic single-slot fallback if multi-slot open returns `EBUSY`/`EINVAL`.
5. **Fast IEEE 802.3 CRC-32 (`common/ps5disp_crc32.c`):** Replaced nibble-by-nibble CRC with slice-by-8 (`~582–616 MB/s` measured under ASan/UBSan on host) plus runtime-dispatched ARMv8 hardware CRC-32 (`__crc32d`/`__crc32w`/`__crc32h`/`__crc32b`, IEEE polynomial — not Castagnoli).
6. **Active-window throughput & bidirectional RTT probes (`ps5/ps5disp_bench.c`, `tablet/ps5disp_sink.c`, `scripts/soak_rung1.sh`):** Measures `active_mbps` strictly over `[first_frame_ns, last_frame_ns]`, adds `PS5DISP_FLAG_ECHO_REQ`/`ECHO_REP` RTT probes (1056-byte non-512-multiple frames), `PS5DISP_FLAG_END_STREAM`, per-slot PRNG seeds, and stdin option passing via `prospero-deploy -i`.

### Rung 2 bidirectional USB multiplexer (`common/ps5disp_mux.*`, `ps5/ps5_usb_mux.c`, `tablet/tablet_usb_mux.c`)
- **Wire framing:** 16-byte LE batch header (`magic="PS5M"`, `version=1`, `flags`, `body_len`, `batch_seq`) + packed 16-byte LE records (`op`, `priority`, `port`, `flow_id`, `payload_len`, `aux`).
- **ZLP-avoidance invariant:** Any TX batch with `0 < total < 65536 && (total % 512) == 0` automatically appends a 16-byte `MUX_OP_NOP` record and sets `PS5DISP_MUX_BFLAG_ZLP_PAD`, eliminating High-Speed zero-length packet stalls.
- **4-lane priority scheduler:**
  - Lane 0 (`CTRL`): `HELLO`, `PING`, `PONG`, `STATS`, TCP control (`OPEN`, `OPEN_OK`, `FIN`, `RST`, `WINDOW`)
  - Lane 1 (`RT`): UDP `47999` (ENet input), `48000` (Opus audio), `48002` (aux audio), `48010` (UDP ctrl)
  - Lane 2 (`VIDEO`): UDP `47998` (HEVC video, bounded 200 KiB / 128-packet drop-oldest ring to prevent bufferbloat)
  - Lane 3 (`TCP`): TCP bulk payload (`47984, 47989, 48010`) with per-flow 256 KiB credit window
- **Fairness & auto-recovery:** Event loop caps TX packing to 2 batches per tick so newly arrived input/audio packets preempt video immediately. Peer disconnect or 3 s silence tears down stale proxy sockets and reconnects automatically in `<2 s`.

### Offline Operator Console (`ui/`, `scripts/embed_ui.py`, `tablet/http_ui.*`)
- Zero-dependency HTML/CSS/JS dashboard embedded directly into `tablet_usb_mux` (`tablet/ui_bundle.h`, 47 KB raw) and served on `http://127.0.0.1:47900` (optional `--ui-dir` dev override).
- Works 100% offline with tablet Wi-Fi OFF; live SSE (`/api/stream`, 500 ms push) with polling fallback (`/api/status`).
- Shows bidirectional signal-path rates, 20 ms glass-to-glass budget bar (USB RTT p95 vs target), 60-second onset-marked Canvas chart, filterable/sortable 8-port matrix, severity-filterable event log, 50-packet on-demand RTT probe (`POST /api/probe`), counter reset, inline-confirmed session re-handshake, `127.0.0.1` copy + `moonlight://` launch, and diagnostic JSON export (`GET /api/diagnostics`).
- Explicitly tags `sim-usb` runs so host simulation is never mistaken for physical hardware metrics.

---

## Verified host-side results (ASan/UBSan + wire simulator)

Run on Linux x86-64 host via `bash scripts/build_all.sh` (all C code built with `-Wall -Wextra -Werror`, zero warnings):

| Judge | Measured result | Status |
|---|---|---|
| `tests/test_proto` (ASan/UBSan) | CRC-32 `582.4 MB/s`, vector `0xCBF43926`, ZLP sweep `0..65536` passed, 4-lane priority & video drop-oldest cap passed, composite USB descriptor parser (`FF:55:01`, `0x82` preserved) passed | **PASS** |
| `tests/test_ffs_descs` (ASan/UBSan) | Byte-exact FunctionFS V2 validation (`105B` descriptors, `27B` strings, FS/HS/SS `64/512/1024`, SS `bMaxBurst=15`) | **PASS** |
| `tests/test_gadget_restore.sh` | All 6 scenarios passed: stale cleanup, foreign `function1` (`mtp.gs0`) preserved, `dummy_udc.0` skipped, guardian `SIGINT` restore in `30 ms`, worker `SIGKILL` restore, `flock` contention rejected | **PASS** |
| `tests/test_rung1_loopback.sh` | Bench `11,826.12 Mbps` / Sink `11,824.56 Mbps` (`45,114` frames, `2.96 GB`, `0` dropped, `0` bad CRC), RTT `100/100` ok (`p50=30 µs`, `p95=38 µs`, `p99=42 µs`) | **PASS (host sim)** |
| `tests/test_rung2_mux.sh` (ASan/UBSan, `--check-zlp`) | TCP SHA-256 + half-close `FIN` across `47984/47989/48010`; `1,189.9 Mbps` UDP video saturation (`106,240` pkts) with concurrent input RTT `p50=169 µs`, **`p99=531 µs`** (fixed from `43,805 µs` after 2-batch fairness cap + realistic 8-slot wire depth); HTTP API & `50/50` probe burst passed; hot-unplug recovered in **`52 ms`**; `zlp_violations=0`, `oversize=0` | **PASS (host sim)** |
| Cross-builds | `ps5/ps5disp_bench.elf` (190K), `ps5/ps5_usb_mux.elf` (190K), `tablet/ps5disp_sink-aarch64` (46K), `tablet/tablet_usb_mux-aarch64` (114K) | **PASS** |
| `impeccable detect --json` | `[]` (0 anti-pattern / contrast / typography findings) | **PASS** |

### Verified physical Redmi Pad Pro USB-C results (tablet ↔ Linux x86-64 `libusb-1.0`)

Hardware: Redmi Pad Pro (`2405CRPFDG`, Android `16`, kernel `5.10.246`, KernelSU root, SELinux `Enforcing`, `a600000.dwc3`, composite alongside `ffs.adb`: `iface=0` ADB, `iface=1` `FF:55:01` `"PS5 Disp"` with DWC3-remapped `ep_out=0x02`, `ep_in=0x82`, `wMaxPacketSize=512`).

| Physical Gate | Measured result | Status |
|---|---|---|
| Rung 1 USB-C bulk soak ([linux_usb_bench.c](tests/linux_usb_bench.c) → `ps5disp_sink`) | Host `356.34 Mbps` / Tablet **`356.37 Mbps`** (`min 351.78`, `max 357.50`), `15.003 s`, `10,198` frames (`668,336,128` B), `dropped=0`, `bad_crc=0`, `short=0`, `read_errors=0` | **PASS (real USB-C)** |
| Rung 1 RTT echoes (`1056B` non-512-multiple frames) | **`200/200` ok**, `p50=195 µs`, `p95=461 µs`, `p99=748 µs`, `max=1197 µs` | **PASS (real USB-C)** |
| Rung 2 mux TCP SHA-256 + console ([test_phys_mux.py](tests/test_phys_mux.py), [linux_usb_mux.c](tests/linux_usb_mux.c)) | `47984/47989/48010` SHA-256 verified (`1.31 MiB / 1.33 MiB`), `50/50` probe burst (`p50=354 µs`, `p95=595 µs`, `p99=1198 µs`), `frame_errors=0`, `usb_errors=0`, `wakelock=true`, `sim_mode=false` | **PASS (real USB-C)** |
| Real-hardware configfs bugs found & fixed | (1) `configfs` `symlink()` requires absolute target `<root>/functions/ffs.ps5disp`; (2) `adbd` reopen race on `USB_STATE=DISCONNECTED` fixed via `350 ms` settle in prepare/restore + `ffs_gadget_rebind_if_empty()`; (3) gated periodic `PING`s on `peer_epoch != 0` so pre-connect queued pings don't skew RTT | **FIXED & VERIFIED** |
| Guardian physical `SIGINT` restore | Forwarded `SIGINT` to worker, removed `function1`, unmounted FunctionFS, removed `ffs.ps5disp`, rebound `a600000.dwc3`, restarted `vendor.usbgadget-hal-1-2` | **PASS (real USB-C)** |

### Verified physical PS5 hardware gates (PS5 ↔ Redmi Pad Pro USB-C)

Tested on jailbroken PS5 (`192.168.1.10`, `ugen2.7`, `HS`) ↔ Redmi Pad Pro (`2405CRPFDG`, `a600000.dwc3`, `iface=1`, `bulk_out=0x02`, `bulk_in=0x82`).

| Gate | Measured result | Target | Status |
|---|---|---|---|
| 1. Sustained PS5 `ugen` → tablet bulk soak (`300 s`, `200` RTT) | Bench **`357.72 Mbps`** / Sink **`357.71 Mbps`** (`min 351.63`, `max 359.55`), **`204,692` frames (`13.41 GB`)**, `dropped=0`, `bad_crc=0`, `read_errors=0`, `200/200` RTT (`p50=345 µs`, `p95=496 µs`, `p99=737 µs`, `max=812 µs`), **4 OUT + 2 IN** async slots, gadget restored | >150 Mbps, 0 errors | **PASS (real PS5)** |
| 2. `Avcap2` TV-less cold boot check (`klog` `:3232`) | HDMI unplugged: `video out mode 0x10 → OpenVideo rc=0 → Start rc=0 → grid=aligned`, **no `rc=0x81950009`** (`1440p`/`4K` returns `rc=0x81950008` without a 1440p/4K sink, so an EDID dummy plug is only needed for native 1440p/4K while TV-less) | TV-less capture | **PASS (1080p60 HEVC; dummy plug only for 1440p/4K)** |
| 3. Rung 2 live mux + `ProsperoSunshine v0.9.4` + Moonlight `v12.2` / Artemis `v20.2.6` | **4 OUT + 4 IN** slots (2 reserved for `CTRL`/`RT`, `1024 pkts / 1.5 MiB` VIDEO ring); Wi-Fi-OFF `127.0.0.1` streaming verified on Moonlight (`54–61.6 Mbps H.264`, `1–2 ms` RTT) and **Artemis** (`HEVC 1080p60`, `83.8 Mbps` cap, `1–2 ms` net RTT / `1 ms` var, `20.7 ms` host, `9.83 ms` decode, `pads=1`, `0` steady-state recoveries); helper UI at [scripts/ps5_control_ui.py](scripts/ps5_control_ui.py) | live Wi-Fi-OFF stream | **PASS (real PS5)** |
| 4. Electrical UDC disconnect/rebind recovery | Auto-rebound `a600000.dwc3` & re-handshook in **`1,249 ms`**, `/serverinfo` HTTP `200 OK`, post-recovery `50/50` RTT (`p50=611 µs`, `p95=1,247 µs`), `frame_errors=0`, `usb_errors=0` | <2 s auto-recovery | **PASS (UDC unbind/rebind; cable pull optional)** |
| 5. Latency breakdown & Path A verdict | Artemis overlay: **`1–2 ms` USB-C (`4%`)**, `20.7 ms` PS5 `Avcap2` host (`65%`), `9.83 ms` Snapdragon 7s Gen 2 decode (`31%`) | Path A baseline | **PASS (Path A)** |
| 6. Path B (`ps5disp-direct`) live end-to-end A/B (`direct/`) | `HEVC 1920x1080@60` (`80 Mbps` cap, `3.50–4.78 Mbps` on idle PS5 menu) + raw 48 kHz stereo PCM (`AAudio` `burst=192`, `EXCLUSIVE`, `LOW_LATENCY`, `266 cb/s`); 10 s steady state at `120 Hz`: **`59.93 fps`**, **`dec=6.59 ms avg` (`5.91–7.29`) / `8.58 ms p95` (`7.71–10.03`)**, `usb_rtt` median **`1.39 ms`** (`1.00–4.23`, `0.87–1.16` in first run), **`0` steady-state drops** (`10` startup pre-IDR), **`0` USB errors** on both ends | Beat Path A decode & remove Sunshine overhead | **PASS (`-3.24 ms` / `-33%` decode)** |

### Path A vs Path B measured A/B comparison (same PS5 `192.168.1.10` ↔ Redmi Pad Pro `2405CRPFDG`)

| Metric | Path A (`ProsperoSunshine` + `ps5_usb_mux` + Artemis) | Path B (`ps5disp-direct`, zero-Sunshine) | Delta |
|---|---|---|---|
| Transport stack | Sunshine + ENet + FEC + RTSP + Opus + 4-lane mux | Raw `"PS5V"` (28 B hdr) + FunctionFS AIO + `127.0.0.1:47950` | Zero middleware |
| Video codec / res | HEVC `1920x1080@60` (`83.8 Mbps` cap) | HEVC `1920x1080@60` (`80 Mbps` cap; `3.50–4.78 Mbps` idle menu) | Parity |
| Audio | Opus over UDP `48000` | Raw 48 kHz stereo `float32` PCM → `int16` `AAudio` (`burst=192`, `EXCLUSIVE`, `64 ms` cap) | Zero Opus latency |
| Measured `dec_avg_ms` | `9.83 ms` | **`6.59 ms`** (`5.91–7.29 ms` over 10 s) | **`-3.24 ms` (`-33%`)** |
| Measured `dec_p95_ms` | N/A (avg only in overlay) | **`8.58 ms`** (`7.71–10.03 ms` over 10 s) | Below Path A avg |
| USB / transport RTT | `1–2 ms` (`1 ms` var) | **`1.39 ms`** median (`1.00–4.23 ms`; `0.87–1.16 ms` first run) | Parity / tighter |
| Steady-state drops / USB errors | `0` recoveries | `0` steady-state drops (`10` startup pre-IDR), `0` USB errors | Parity |
| Controller forwarding | **Yes** (`pads=1`, tablet-attached gamepad) | **Yes** (`libSceMbus` bound virtual DualSense, `054C:0CE6` batt/touchpad/rumble/lightbar/gyro) | **Feature parity** |

> **Path B v2/v3 live hardware verification (`Ps5DispDirect.apk` `205K`, static `libc++`):**
> - Auto-detected PS5 FW `11.60` + profiles (`AsherRob20`, `User1`), calibrated invariant **`tsc=1596406.3 ticks/ms`**, reserved 1/4 Bulk OUT slots for RT audio/PONG/pad output, and drained DualSense IN transfers mid-keyframe.
> - Bluetooth DualSense (`054C:0CE6`, `batt=45%`, `vib=true`, `light=true`, `touch=true`, `gyro=true`) bound silently via `libSceMbus` (`bind_rc=0`, `waits=0`, zero profile prompt: `[onDeviceAdded] Assigned device userId:0x11d0ae05`).
> - Explicit Qualcomm **`c2.qti.*.decoder.low_latency`** silicon (`70 Mbps` SM7435 hardware ceiling, `vendor.qti-ext-dec-picture-order.enable=1`), decoupled decode-input queue thread (`30 ms` timeout), and **60 Hz `releaseOutputBufferAtTime` PLL (`Smooth Pacing`)**.
> - **Live v3 measured gameplay (`H.264 70 Mbps` cap, `13–41 Mbps` active 3D scene):** **`c2.qti.avc.decoder.low_latency`**, **`59.5–60.5 fps`**, **`dec=7.62–8.75 ms avg / 9.29–11.88 ms p95`** (`-2.2 ms` vs generic decoder), **`pace_p95=0.14–0.26 ms`** deviation from `16.667 ms`, **`usb_rtt=0.80–1.45 ms`**, **`pad_tx=602 == pad_rx=602` (`pad_err=0`, `usb_errs=0`, `0` steady-state drops)**.
> - **v4 integrated kernel `hidraw0` DualSense adapter (`Ps5DispDirect.apk` `205K`):** Verified `/dev/hidraw0` (`054C:0CE6` BT), **`EVIOCGRAB` locked on `event11` (gamepad) + `event13` (touchpad)** while streaming / `Pad Adapter` active (eliminating touchpad-as-mouse cursor & PS button hijacking) and cleanly released on exit; `mode=PAD_ONLY` verified **`+61 pkts/s` 1:1 `hid_tx → pad_rx`**, `bind_rc=0`, `pad_err=0`, `usb_errs=0`. Extends `PAD_OUTPUT` to `32 B` carrying exact PS5 adaptive trigger blocks (`L2`/`R2`) to BT Report `0x31`.
> - **v0.3.0 / v0.3.1 all-in-one APK:** Bundles both `assets/ps5_direct_disp.elf` and `assets/ps5disp_direct_daemon` directly inside the APK (`OneClickSetup.java`) with Top Bar **`PS5 IP`** + **`Send ELF`** + **`One-Click Setup & Start`**, DTIM-tolerant `:9021` connect (`2500 ms` direct / `1800 ms` ARP+`/24` scan), socket reuse, PS5 stdout/stderr drain, and companion Path B KernelSU boot script at [scripts/ksu_ps5disp_direct_service.sh](scripts/ksu_ps5disp_direct_service.sh).
> - **v0.4.0 Silicon-to-Glass Engine (`Ps5DispDirect.apk` `393K`, judged by [scripts/bench_glass_latency.py](scripts/bench_glass_latency.py)):** Adds self-tuning root Silicon Engine in `ps5disp_direct_daemon` (big-core `4–7` pinning + `SCHED_FIFO 50` + `mlockall`, `tcp_low_latency=1`, `cpu4` `scaling_min_freq` boosted to `1.65 GHz` while streaming and auto-restored to `691.2 MHz` on stop, `dwc3` IRQ `318` → CPU 4 `SCHED_FIFO 55` & `msm-vidc` IRQ `204` → CPU 5, **`media.hwcodec` auto-pinned via `/proc/<pid>/cmdline` → all `18` threads / `5/5` `-19` decoder workers locked on cores `4–7`**, `8 RX / 4 TX` AIO, `TCP_QUICKACK`), PS5 `5 OUT + 3 IN` `ugen` slots + `4 ms` pad output poll + `50 µs` loop + `SIGHUP` ignore, JNI zero-alloc 6-buffer AU pool + `pcm16_scratch`, `OPERATING_RATE=480` (accepted live on SM7435), and **Direct Native VSYNC** default (`Smooth Pacing` OFF won both latency and cadence in live `BLAST` A/B!).
>   - **Live Redmi Pad Pro (`1920x1080 HEVC c2.qti.hevc.decoder.low_latency`) BEFORE (`v0.3.1`) → AFTER (`v0.4.0`, `N=126` `BLAST` frames / `15 s`, `16.75–25.19 Mbps`, `0` mid-stream drops):**
>     - `dec_avg`: `9.0–10.1 ms` → **`5.21 ms` p50** (`5.04 ms` min, **`-44%`**)
>     - `dec_p95`: `12.0–15.6 ms` → **`6.21 ms` p50** (**`-49.5%`**)
>     - `usb_rtt`: `1.2–1.8 ms` (max **`8.60 ms`**) → **`0.79 ms` p50 / `1.16 ms` max** (**`-86.5%` tail max**)
>     - `HW_VSYNC` cadence: **`125 / 125` (`100.0%`) within `±1 ms` of `16.67 ms`** (`p95_dev = 0.06 ms`, `max_dev = 0.13 ms`)
>     - Total tablet glass (`au_rx → HW_VSYNC`, `BLAST col0` includes decode in Direct Native mode): **`22.38 ms` p50** (`24.06 ms` p95, `24.26 ms` max; `dec 5.21 + post_dec_SF 17.17 ms`) — beating timestamped `Smooth Pacing ON` (`5.54 dec + 10.61 hold + 10.40 SF = 26.55 ms`, `93.6%` within `±1 ms`).
> - **v0.5.0 Hardware Frontiers (`Ps5DispDirect.apk` `401K`, all 4 frontiers verified live on PS5 `192.168.1.10` ↔ Redmi Pad Pro `2405CRPFDG`):**
>   - **Frontier 1 — Zero-queue `EGL_SINGLE_BUFFER` Front-Buffer GLES3 Renderer (default ON):** `AImageReader` (`PRIVATE`, `GPU_SAMPLED_IMAGE`, `maxImages=4`) → `AHardwareBuffer` → `EGLImageKHR` → `GL_TEXTURE_EXTERNAL_OES` → aspect-preserving 16:9 letterbox (`AImage_getCropRect`) → `EGL_SINGLE_BUFFER` (`EGL_KHR_mutable_render_buffer`, `EGL_ANDROID_front_buffer_auto_refresh=1`, `EGL_CONTEXT_PRIORITY_HIGH_IMG=1`, `"ps5-gl"` pinned cores `4–7` `nice -19`). Verified live: HWC Comp Type `DEVICE`, **`0` `SurfaceFlinger` BLAST commits**, continuous `120 Hz` auto-refresh (`8.33 ms` HW_VSYNC interval), **`dec_avg=5.22 ms` p50 (`4.98 ms` min)**, **`blit_avg=2.42 ms`**, **`usb_rtt=0.70 ms` p50 (`1.19 ms` max)**, **`0` mid-stream drops** (`drops=2→2`), est. `au_rx → panel scanout` **`~11.81 ms`** (`7.64 ms` RAM + `~4.17 ms` avg `120 Hz` phase — roughly **half** of `22.38 ms` BLAST!). Upright, razor-sharp, clean 16:9 letterbox, zero tearing/green border.
>   - **Frontier 2 — 10-bit HDR10 (`HEVC10 / BT.2020 / PQ`) passthrough (opt-in toggle, auto-disables Front-Buffer):** `DIRECT_CTRL_FLAG_HDR` (`0x0004u`), `ps_capture_set_ten_bit(1u)` with automatic 8-bit SDR fallback, `color-standard=6`/`color-transfer=6`/`color-range=2`, `COLOR_MODE_HDR`. **Verified live on TV-less PS5 `11.60`:** `host_info` `"hdr":1`, `AMediaCodec` `video/hevc HDR10`, `59.9–60.0 fps`, **`dec_avg=5.26 ms` p50 (`4.97 ms` min)**, `usb_rtt=0.68 ms` p50, `0` mid-stream drops (`drops=4→4`). Honest trade-off: `SurfaceFlinger` switches to an extra tone-mapping composition pass onto the SDR LCD (`31.04 ms` p50 `au_rx→HW_VSYNC` vs `22.38 ms` 8-bit BLAST, `75.2%` within `±1 ms`), so 8-bit `HEVC + Front-Buffer` stays the lowest-latency default.
>   - **Frontier 3 — H.264 vs HEVC (`op_rate=480`, `hwcodec_pinned=18`, `70 Mbps`, Direct Native BLAST):** **HEVC wins decisively** — `dec_avg`: HEVC **`5.21 ms` p50** (`5.04` min) vs H.264 **`5.98 ms` p50** (`5.55` min); total glass: HEVC **`22.38 ms` p50 (`125/125 = 100.0%` within `±1 ms`)** vs H.264 **`26.74 ms` p50 (`96/125 = 76.8%` within `±1 ms`)**; `usb_rtt` parity (`0.58–1.14 ms`).
>   - **Frontier 4 — DualSense Bluetooth low-latency interop ([scripts/bt_dualsense_lowlat.sh](scripts/bt_dualsense_lowlat.sh)):** Backs up and updates `/data/misc/bluedroid/interop_database_dynamic.conf` (`bluetooth:bluetooth 660`, SELinux restored) to add `DualSense Wireless Controller` + OUI `9c:54:1c` under `INTEROP_DISABLE_SNIFF`, `INTEROP_HID_PREF_CONN_ZERO_LATENCY`, `INTEROP_HID_HOST_LIMIT_SNIFF_INTERVAL`, `INTEROP_UPDATE_HID_SSR_MAX_LAT=0x0000` (toggle Bluetooth OFF/ON once to activate; measure with `--measure-hz`).
>   - **Launcher & telemetry polish:** Tightened vertical spacing so all 4 toggle rows + `PS5 Controller Profile` fit 100% above the fold even with the StatusBar visible (`2560x1600`), dynamic `cpu4` ~70% boost freq lookup (verified restored to `691200` on exit), and `scripts/bench_glass_latency.py` updated for `HEVC10` / `fb=1` zero-queue reporting.
> - **v0.5.1 / v0.5.2 Bug Fixes (`Ps5DispDirect.apk` `405K`, verified live on PS5 `192.168.1.10` ↔ Redmi Pad Pro `2405CRPFDG`):**
>   - **DualSense stuck nonstop rumble fixed via kernel `hid-playstation.c` `EV_FF` + `leds` (`v0.5.2`):** On modern DualSense firmware (`0x010f0000`, `hardware_version=0x00000711`), raw `/dev/hidraw0` `0x31` output writes collided with the tablet's bound `hid-playstation.c` kernel driver (`output_seq` + `COMPATIBLE_VIBRATION2`). [dualsense_hidraw.c](direct/tablet/dualsense_hidraw.c) now keeps `<0.3 ms` raw `/dev/hidraw0` input + `EVIOCGRAB`, sends one clean `COMPATIBLE_VIBRATION2` BT `0x31` clear packet on open to wipe any stale state, and routes all live rumble through kernel `EV_FF` (`FF_RUMBLE` on `/dev/input/event11` with kernel-enforced `1000 ms` `replay.length` auto-stop timer + immediate `EV_FF value=0` stop) and lightbar RGB through kernel `.../leds/*:rgb:indicator/multi_intensity`. Verified live across controller reconnect (`000C` → `000D`): `evdev FF opened`, `rgb led opened`, `ff-out: heavy=25/15/3/2/50/62 id=1 → 0,0`, `ps5-triggers` `03 05 00...05 00...`, zero `EVIOCSFF` errors, zero stuck vibration.
>   - **Front-Buffer white edge artifacts fixed & tear-free default restored (`v0.5.1`):** Hardened [front_buffer_renderer.cpp](direct/android/jni/front_buffer_renderer.cpp) with `AHardwareBuffer_Desc` true size (`aimage=1920x1080` vs allocated `ahb=1920x1088` — previous code sampled into the 8-row padding!), 4:2:0-safe UV clamp, opaque alpha `1.0`, `GL_SCISSOR_TEST`, `AImageReader_acquireLatestImageAsync` + `EGL_ANDROID_native_fence_sync` (`fence_sync=1`), and clean `fb=1→fb=0` teardown + `recreateSurfaceView()` + fatal `AMediaCodec` loop exit (verified same-process `pid 28028`: `fb=1` `59.9–60.0 fps` → `fb=0` `60.0 fps`, `21.99 ms` p50, `0` `Released state` errors, `0` mid-stream drops). Because `EGL_SINGLE_BUFFER` can still exhibit rare Adreno UBWC async scanout artifacts during rapid motion, **default `Front-Buffer` is now OFF** (clean tear-free `Direct Native BLAST`; `Front-Buffer` stays available as an opt-in toggle).
> - **v0.5.3 Zero-Stutter Silicon Engine v2 (`Ps5DispDirect.apk` `405K`, verified live on PS5 `192.168.1.10` ↔ Redmi Pad Pro `2405CRPFDG`):**
>   - **Root causes fixed from 101.8-min live gameplay audit (`6,109 s`, `0→0` daemon ring drops, `4→4` USB errors):** (1) **Silicon Engine v2** in [ps5disp_direct_daemon.c](direct/tablet/ps5disp_direct_daemon.c) pauses `msm_irqbalance` (`SIGSTOP` → `T`) while streaming and resumes (`SIGCONT` → `S`) on stop/exit (plus guardian fallback safety net), boosts both `cpu4` (`1900800`) and `cpu0` (`1324800`) (both verified restored to `691200` on exit), and runs a `2 s` anti-drift refresh re-pinning self (`f0`, `SCHED_FIFO 50`), `dwc3` IRQ `318`→CPU 4 (`SCHED_FIFO 55`), `msm-vidc` IRQ `204`→CPU 5, `media.hwcodec`, and `com.ps5disp.direct` `ps5-*` threads; (2) **Tight PS5 VBV peak cap** in [ps5_direct_disp.c](direct/ps5_direct_disp.c) (`peak_bps = 1.125× avg_bps`, `95 Mbps` cap at 1080p vs old `1.5×` / `150 Mbps`); (3) **Smooth Pacing hysteresis fix** in [ps5disp_direct_jni.cpp](direct/android/jni/ps5disp_direct_jni.cpp) (removed double-counted lead / `P/4` slip), SM7435-honest bitrate presets `{40, 55, 65, 70, 85}` (Quick Panel `{40, 60, 70}`), and one-time `opt_rev=1` migration to `70 Mbps` + `Smooth Pacing OFF` + `Front-Buffer OFF`.
>   - **Measured BEFORE (`v0.5.2`, `100 Mbps + Smooth Pacing ON`) → AFTER (`v0.5.3`, `70 Mbps + Direct Native BLAST`, `20 s` active stream up to `63.91 Mbps`):** `dec_avg` `6.76` → **`4.86 ms` p50 (`4.46 ms` min)**, `dec_p95` at heavy `55–64 Mbps` scenes `16.6–18.4 ms` → **`5.75–6.21 ms` (`-66%`)**, `usb_rtt` `1.55 / 5.36` → **`0.63 ms` p50 / `1.45 ms` max**, `HW_VSYNC` `114/125` (`91.2%`, `p95_dev=8.33 ms`) → **`122/125` (`97.6%`, `p95_dev=0.06 ms` — `139×` tighter!)**, `drops=4→4` (`0` mid-stream), `TOTAL tablet glass` `25.75 ms` p50 (`~22.3 ms` typical), `msm_irqbalance` verified `T` during stream / `S` on exit, `cpu4`/`cpu0` restored to `691200`.
> - **13-minute live v3 gameplay audit (`c2.qti.hevc.decoder.low_latency` @ `70 Mbps`, `N = 751 s`):** **`59.94 fps` mean**, **`dec_avg=7.49 ms p50` (`7.72` mean / `8.96` p95)**, **`dec_p95=10.13 ms p50`**, **`pace_p95=0.30 ms p50`**, **`usb_rtt=1.20 ms p50`**, **`4` mid-stream drops in `~46,600` frames (`99.991%`)**, `0` USB / daemon / pad errors (`30,655` pkts).
> - Keep `/data/prosperosunshine/control_lan` deleted on untrusted LANs when returning to Path A.

> **Real-PS5 fixes applied in this series:**
> 1. **FreeBSD `config_index` vs `bConfigurationValue`** (`ps5/ps5_usb.h/.c`): `USB_GET_CONFIG`/`USB_SET_CONFIG` take 0-based `config_index`, not `bConfigurationValue`; fixed and `data_fd` opened after config switch.
> 2. **Bulk OUT RT/CTRL slot reservation** (`ps5/ps5_usb_mux.c`): 2-batch-per-tick fairness cap + 2 of 4 OUT slots reserved for `CTRL`/`RT` so ENet input/audio never stalls behind 256 KB of queued video in xHCI.
> 3. **High-bitrate VIDEO ring** (`common/ps5disp_mux.h`): expanded `VIDEO` TXQ from `128 pkts / 200 KiB` to `1024 pkts / 1.5 MiB` to absorb 80–150 Mbps HEVC keyframe bursts.
> 4. **Control socket helper & live stats UI** (`scripts/ps5_control_ui.py`): zero-dependency LAN web UI for `ProsperoSunshine` TCP `47995` (PIN pairing, Web UI login setter, 1 s `STATUS`/`STREAMS`/`DEVICES` telemetry + 60 s Canvas bitrate/RTT chart).

---

## Build & hardware procedure

```sh
export PS5_PAYLOAD_SDK="$HOME/.cache/ps5audiobridge/ps5-payload-sdk"

# Build everything and run all offline ASan/UBSan judges + cross-builds
bash scripts/build_all.sh

# Rung 1 hardware soak (requires Wi-Fi ADB + PS5 elf loader on port 9021)
export PS5_HOST=<PS5_IP>
export ADB_SERIAL=<tablet_serial>
SECONDS_TO_RUN=300 RTT_PROBES=200 bash scripts/soak_rung1.sh

# Rung 1 TV-less / Avcap2 klog check
bash scripts/klog_capture.sh ps5_klog.log

# Rung 2 deployment (pushes tablet_usb_mux + launcher, deploys ps5_usb_mux.elf)
bash scripts/deploy_mux.sh
# On tablet (Termux or adb shell):
sh /data/local/tmp/ps5disp_launch.sh
# Operator Console: http://127.0.0.1:47900
# Moonlight Host:   127.0.0.1 (with Wi-Fi OFF)
```

---

## Repository layout

```
ps5disp/
├── common/
│   ├── ps5disp_proto.h         # shared LE wire header, flags, frame encode/check, seq tracker
│   ├── ps5disp_crc32.c         # fast slice-by-8 + runtime-dispatched ARMv8 IEEE CRC-32
│   ├── ps5disp_mux.h/.c        # Rung 2 mux framing, ZLP avoidance, 4-lane TXQ, RTT tracker
│   └── ps5disp_sim_wire.h/.c   # AF_UNIX length-prefixed framing for --sim-usb host testing
├── ps5/
│   ├── Makefile                # prospero.mk ELFs + host sim binaries
│   ├── ps5_usb.h/.c            # discovery, config parser, full ep_addr, single-slot fallback
│   ├── ps5disp_bench.c         # Rung 1 bulk OUT bench + RTT echo probes + EOS
│   └── ps5_usb_mux.c           # Rung 2 PS5-side TCP/UDP multiplexer proxy
├── tablet/
│   ├── Makefile                # ui_bundle.h + host + Android NDK r27 aarch64 builds
│   ├── ffs_gadget.h/.c         # configfs, dynamic slot, dummy_udc filter, lock, wakelock, guardian
│   ├── ffs_aio.h/.c            # direct Linux AIO + eventfd wrapper for FunctionFS ep1/ep2
│   ├── http_ui.h/.c            # embedded non-blocking HTTP/1.1 + SSE operator telemetry server
│   ├── ps5disp_sink.c          # Rung 1 FunctionFS AIO sink + echo responder
│   └── tablet_usb_mux.c        # Rung 2 tablet-side mux + embedded operator console
├── ui/
│   ├── index.html              # zero-dependency offline operator console markup
│   ├── styles.css              # calibrated night-room palette & responsive Operate layout
│   └── app.js                  # SSE client, Canvas 60s onset chart, filters, probe controls
├── scripts/
│   ├── embed_ui.py             # inlines ui/* into tablet/ui_bundle.h
│   ├── build_all.sh            # full offline build + ASan/UBSan judges + cross-builds
│   ├── build_rung1.sh          # Rung 1 build + host tests
│   ├── deploy_ps5.sh           # send ELF via prospero-deploy
│   ├── deploy_tablet.sh        # push Rung 1 sink to tablet
│   ├── deploy_mux.sh           # deploy Rung 2 mux to tablet + PS5
│   ├── tablet_launch.sh        # one-tap Termux/su offline launcher
│   ├── soak_rung1.sh           # 5-min Rung 1 soak + RTT + guardian restore check
│   └── klog_capture.sh         # capture PS5:3232 klog for Avcap2/81950009
├── tests/
│   ├── Makefile                # ASan/UBSan default build
│   ├── usb_wire_sim.c          # bidirectional USB wire sim with --check-zlp & disconnect injection
│   ├── test_proto.c            # CRC-32, framing, ZLP sweep, priority TXQ, USB descriptor parser
│   ├── test_ffs_descs.c        # byte-level FunctionFS V2 descriptor validator
│   ├── test_gadget_restore.sh  # 6-scenario guardian/configfs/flock/dummy_udc test
│   ├── test_rung1_loopback.sh  # Rung 1 wire-sim loopback + 100 RTT echoes
│   ├── test_mux_e2e.py         # Rung 2 e2e verifier (TCP SHA, UDP sat vs RT, hot-unplug, HTTP)
│   ├── test_rung2_mux.sh       # Rung 2 e2e runner
│   ├── linux_usb_bench.c       # Linux libusb-1.0 physical Rung 1 host peer
│   ├── linux_usb_mux.c         # Linux libusb-1.0 physical Rung 2 mux host peer
│   └── test_phys_mux.py        # physical USB-C Rung 2 TCP SHA-256 + console probe verifier
├── DESIGN.md                   # Impeccable UI design system tokens & layout spec
├── HANDOFF.md                  # complete engineering handoff & hardware runbook
├── PRODUCT.md
└── README.md
```
