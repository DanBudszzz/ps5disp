# ps5disp — PS5 USB-C portable display bridge

Turn a rooted Android USB-C tablet into a **zero-Wi-Fi, single-cable portable PS5 monitor**: video, audio and controller input tunneled over the PS5's front USB-C port using a custom FunctionFS vendor interface on the tablet and a raw FreeBSD `ugen` bulk host on the PS5.

> **Status: Rung 1 (transport build).** The Rung 1 sources and binaries cross-build cleanly and the host-side protocol and gadget-restore tests pass. The live hardware gates (5-minute USB soak, TV-less `Avcap2` check) have **not** been executed yet because no PS5 or tablet was attached to the build host.

---

## Why this design

| Rejected path | Reason |
|---|---|
| DisplayPort Alt Mode | Tablet has no DP-in sink hardware |
| UVC webcam gadget | PS5 is USB Host, not USB Gadget |
| RNDIS / USB Ethernet tethering | Stock PS5 Orbis does not expose Android USB tethering as a system NIC |
| Android kernel gadget driver | Use existing FunctionFS + configfs gadget instead |

The design keeps the transport layer modular so the streaming stack can be swapped without touching USB framing:

- **Path A (primary):** `ProsperoSunshine` runs on the PS5 at `127.0.0.1` (TCP `47984, 47989, 48010`; UDP `47998-48000, 48002, 48010`). `ps5-usb-mux.elf` and `tablet-usb-mux` multiplex those flows over bulk IN/OUT; Moonlight on the tablet connects to `127.0.0.1`.
- **Path B (fallback/upgrade):** `Avcap2` Annex-B HEVC + PCM → FunctionFS → native Android `MediaCodec` (`KEY_LOW_LATENCY=1`) + `SurfaceView` + `AudioTrack`, if profiling shows Sunshine/Moonlight is the barrier to <20 ms glass-to-glass.

```
 PS5 (USB Host)                                      Tablet (USB Device / Gadget)
┌──────────────────────────┐                      ┌──────────────────────────────┐
│ ps5-usb-mux.elf          │                      │ tablet-usb-mux               │
│  ├─ ProsperoSunshine     │                      │  ├─ TCP/UDP fan-out          │
│  │   127.0.0.1:479xx     │   ep1 Bulk OUT 64KB  │  │   127.0.0.1:479xx       │
│  └─ ugen USB_FS_* async  │ ◄─────────────────── │  ├─ FunctionFS ffs.ps5disp   │
│     /dev/usb/*.*.0       │                      │  │   /dev/usb-ffs/ps5disp   │
│     FF:55:01 found       │   ep2 Bulk IN        │  └─ Moonlight (127.0.0.1)    │
│                          │ ───────────────────► │     configfs g1 function1    │
└──────────────────────────┘                      └──────────────────────────────┘
          front USB-C, USB 2.0 High-Speed (~280-340 Mbps bulk ceiling)
```

**Rung 1 current path:** `ps5disp_bench.elf` (PS5) → bulk OUT → `ps5disp_sink` (tablet FunctionFS), proving the raw wire before any streaming stack is involved.

---

## Confirmed / verified environment

- **Console:** jailbroken PS5 firmware **11.60**; ELF loader on TCP `9021`, `klog` on TCP `3232`.
- **Verification host:** Linux, `ps5-payload-dev/sdk` at `~/.cache/ps5audiobridge/ps5-payload-sdk` (prospero clang/lld, FreeBSD `dev/usb/usb_ioctl.h`), Android NDK r27 at `~/Android/Sdk/ndk/27.2.12479018`.
- **Tablet:** rooted Redmi Pad Pro, Termux + `su`, Moonlight installed; control over Wi-Fi ADB or Termux SSH while the USB-C port is plugged into the PS5.
- **Tablet gadget state:** `/config/usb_gadget/g1`, real UDC `a600000.dwc3` (`vendor.usb.controller`), active HAL `vendor.usbgadget-hal-1-2` (`vendor.usb.use_gadget_hal=1`), link `high-speed` (USB 2.0). **Ignore `sys.usb.controller=dummy_udc.0`.**

---

## Repository layout

```
ps5disp/
├── common/
│   └── ps5disp_proto.h        # shared wire header, CRC32, frame validation, sequence tracker
├── ps5/
│   ├── Makefile               # prospero.mk cross-build + deploy target
│   └── ps5disp_bench.c        # Rung 1 PS5 host: discovery + 4x64KB async bulk OUT bench
├── tablet/
│   ├── Makefile               # host + Android aarch64 builds
│   ├── ffs_gadget.h/.c        # configfs/FunctionFS setup, descriptors, guardian restore helpers
│   └── ps5disp_sink.c         # Rung 1 tablet daemon: FFS sink, integrity stats, crash-safe guardian
├── scripts/
│   ├── build_rung1.sh         # build + host tests (PS5 ELF, tablet host + aarch64)
│   ├── deploy_ps5.sh          # send ELF with prospero-deploy
│   ├── deploy_tablet.sh       # push aarch64 daemon to /data/local/tmp via adb
│   ├── soak_rung1.sh          # orchestrated 5-minute PS5→tablet soak gate
│   └── klog_capture.sh        # capture PS5:3232 klog for Avcap2/81950009 TV-less check
├── tests/
│   ├── test_proto.c           # CRC32 vector, header round-trip, bad-frame rejection, seq gaps
│   ├── test_gadget_restore.sh # fake configfs test of stale cleanup + guardian restore
│   └── Makefile
└── README.md
```

---

## Wire protocol (`common/ps5disp_proto.h`)

Every bulk transfer carries exactly one frame, encoded explicitly in little-endian bytes:

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 4 | `magic` | `0x50533544` (`"PS5D"`) |
| 4 | 2 | `version` | `1` |
| 6 | 2 | `flags` | reserved (`0`) |
| 8 | 8 | `seq` | monotonic 64-bit sequence |
| 16 | 4 | `payload_len` | `65504` for the Rung 1 64 KB transfer |
| 20 | 4 | `crc32` | CRC-32/IEEE over payload |
| 24 | 8 | `timestamp_ns` | sender monotonic timestamp |

- Frame size is fixed at `PS5DISP_XFER_SIZE = 65536` (32-byte header + 65,504-byte payload), matching the tablet's FunctionFS read request so transfers complete without a ZLP.
- CRC uses a compact 16-entry nibble table (thread-safe, no init required).
- `ps5disp_seq_update()` tracks received frames, gaps (`dropped`), and duplicates/reordering.

---

## USB interface

FunctionFS V2 descriptors written by the tablet daemon (`ffs_gadget.c`):

- Interface class `0xFF`, subclass `0x55`, protocol `0x01`, two bulk endpoints, `iInterface = 1` (`"PS5 Disp"`).
- Bulk **OUT ep1** (`0x01`) — PS5 → tablet, FS 64 / HS 512 / SS 1024 bytes max packet.
- Bulk **IN ep2** (`0x82`) — tablet → PS5, FS 64 / HS 512 / SS 1024 bytes max packet.
- Supplied in FS, HS and SS descriptor sets (`fs_count=3`, `hs_count=3`, `ss_count=5`).
- Kernel rewrites endpoint addresses if the UDC maps them differently; the PS5 bench parses the actual endpoint addresses from `USB_GET_FULL_DESC` instead of assuming them.

### PS5 host discovery & IO

1. Scan `/dev/usb/*.*.0` (as verified on the target), plus `/dev/ugen*.*` and `/dev/usbctl` (`USB_READ_DIR`) fallbacks.
2. Open control handle and issue `USB_GET_FULL_DESC` for each configuration; parse raw descriptors for interface `FF:55:01` with one bulk OUT and one bulk IN endpoint.
3. Open a second handle, read/set configuration (`USB_GET_CONFIG` / `USB_SET_CONFIG`), then call:
   - `USB_FS_INIT` with 4 endpoint slots,
   - `USB_FS_OPEN` per slot (`ep_no = bulk OUT endpoint number`, `max_bufsize = 65536`, `max_frames = 1`),
   - `USB_FS_START` on all 4 slots (pipelined),
   - `poll()` + drain `USB_FS_COMPLETE` until `EBUSY`, refilling and resubmitting immediately.
4. Report per-second throughput and a final `SUMMARY` / `GATE role=bench` line.

### Tablet gadget lifecycle & crash safety

`ps5disp_sink` forks a **guardian** before touching the gadget. The guardian ignores `SIGINT/SIGTERM/SIGHUP`, waits on a pipe for the worker's modification marker, and after the worker exits for **any** reason (clean exit, error, crash, signal) it:

1. writes an empty binding to `/config/usb_gadget/g1/UDC`,
2. removes `configs/<cfg>/function1` only if it points at `ffs.ps5disp` (never touches `function0 -> ffs.adb`),
3. unmounts `/dev/usb-ffs/ps5disp`,
4. removes `functions/ffs.ps5disp`,
5. rebinds the saved original UDC (`a600000.dwc3` fallback),
6. restarts `vendor.usbgadget-hal-1-2` via `setprop ctl.start`.

The worker also uses a self-pipe for signal-safe shutdown, and the tablet daemon stops `vendor.usbgadget-hal-1-2` and waits for `init.svc.* = stopped` before modifying `g1`.

---

## Build

```sh
cd ps5disp
export PS5_PAYLOAD_SDK="$HOME/.cache/ps5audiobridge/ps5-payload-sdk"
bash scripts/build_rung1.sh
```

Artifacts:

| Artifact | Description |
|---|---|
| `ps5/ps5disp_bench.elf` | PS5 ELF payload (`ps5disp-bench`) |
| `tablet/ps5disp_sink-aarch64` | Android aarch64 root daemon (stripped) |
| `tablet/ps5disp_sink` | host build for local tests |

Host tests run as part of `build_rung1.sh`:

- `tests/test_proto.c` — CRC-32 check vector, header encoding, bad magic/version/length/CRC rejection, sequence gap accounting.
- `tests/test_gadget_restore.sh` — fake configfs tree to verify stale-link cleanup, preservation of `function0`, UDC restoration, and HAL stop/start ordering without real gadget hardware.

---

## Rung 1 hardware procedure

```sh
export PS5_PAYLOAD_SDK="$HOME/.cache/ps5audiobridge/ps5-payload-sdk"
export PS5_HOST=<PS5_IP>
export ADB_SERIAL=<tablet_serial_from_adb_devices>

# 1. Build + host tests
bash scripts/build_rung1.sh

# 2. Push the tablet daemon
bash scripts/deploy_tablet.sh

# 3. Start the sink on the tablet as root (keeps running until signalled)
adb -s "$ADB_SERIAL" shell \
  "su -c 'nohup /data/local/tmp/ps5disp_sink > /data/local/tmp/ps5disp_sink.log 2>&1 < /dev/null &'"

# 4. Run the 5-minute soak (starts sink, runs bench, stops sink, evaluates gates)
bash scripts/soak_rung1.sh

# 5. TV-less / Avcap2 check: capture klog while unplugging HDMI / cold-booting without HDMI
bash scripts/klog_capture.sh ps5_klog.log
```

### Rung 1 pass criteria (not yet measured)

| Gate | Target | Current status |
|---|---|---|
| Sustained PS5 → tablet bulk throughput | >150 Mbps over 5 min | pending hardware |
| Dropped sequence numbers | 0 | pending hardware |
| Bad magic / bad CRC / short frames | 0 | pending hardware |
| USB transfer stalls / read errors | 0 | pending hardware |
| `ProsperoSunshine` headless check | klog shows whether `Avcap2` sink-loss `rc=0x81950009` requires HDMI dummy plug on TV-less cold boot | pending hardware |

---

## Roadmap

### Rung 2 — bidirectional USB multiplexer (`ps5-usb-mux.elf` + `tablet-usb-mux`)
- Framed multiplexer over `ep1` (OUT) / `ep2` (IN) carrying TCP streams (RTSP/HTTPS/control) and UDP datagrams (HEVC video, Opus audio, ENet input over USB, no HoL blocking for video).
- Double-buffered/pipelined async transfers on both ends; disable USB autosuspend while active.
- `ProsperoSunshine` on `127.0.0.1` + Moonlight on tablet `127.0.0.1`, tablet Wi-Fi completely OFF.
- Hot-unplug/replug detection and <2 s automatic recovery without rebooting the console.

### Rung 3 — daily-driver polish & <20 ms profiling
- PS5 autoload config + one-tap Termux/Magisk launcher on the tablet (gadget start, mux bridge, launch Moonlight).
- Stage-by-stage latency profile: USB transfer, socket mux, Moonlight decode stats, `dumpsys SurfaceFlinger --latency`.
- 240 fps optical glass-to-glass measurement (DualSense input or stopwatch on PS5 vs tablet display), reporting honest median/p95 ms.
- Pivot to Path B only if profiling proves Sunshine/Moonlight is the barrier.

---

## Known limitations in this build

- No live PS5/tablet was attached during generation, so `SUMMARY`/`GATE` outputs have not been produced for Rung 1.
- `ps5-usb-mux`, tablet-side port forwarding, and the native decoder path are not implemented yet.
- `ProsperoSunshine` itself is an external component; the PS5/tablet integration for Rung 2 is not in this repository yet.
