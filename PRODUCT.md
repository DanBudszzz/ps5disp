# Product

<!-- impeccable:product-schema 1 -->

## Platform

web

## Stack

Zero-dependency static HTML/CSS/JS bundled into `tablet/ui_bundle.h` via `scripts/embed_ui.py` and served directly by `tablet_usb_mux` over `127.0.0.1:47900` (with optional `--ui-dir` development override). No external CDNs, remote fonts, or build-time JS frameworks.

## Users

The owner/operator of a jailbroken PS5 (firmware 11.60) and a rooted Android USB-C tablet (Redmi Pad Pro) using a single front USB-C cable as a zero-Wi-Fi portable monitor. They open this console before or between play sessions — or from a host laptop via `adb forward` — to verify cable health, throughput headroom, latency against a 20 ms budget, per-port Sunshine/Moonlight flows, and USB recovery status.

## Product Purpose

`ps5disp` turns a rooted Android tablet into a zero-Wi-Fi, single-cable portable PS5 monitor by tunneling video, audio, and controller input over a custom USB vendor interface (`FF:55:01`) using raw FreeBSD `ugen` bulk transfers on the PS5 and Linux FunctionFS + AIO on the tablet. Success means sustained high-throughput video (>150 Mbps ceiling margin), sub-millisecond to low-millisecond USB RTT without input head-of-line blocking, <2 s automatic recovery after hot-unplug, and an operator console that confirms link integrity at a glance offline.

## Positioning

Unlike Wi-Fi Remote Play, DisplayPort Alt Mode (unsupported by the tablet), UVC gadgets (PS5 is host), or USB Ethernet tethering (unsupported by stock Orbis), `ps5disp` multiplexes `ProsperoSunshine`/Moonlight TCP and UDP flows directly across two bulk endpoints (`ep1` OUT / `ep2` IN) with strict 4-lane priority scheduling, ZLP-avoidance framing, and a crash-safe gadget guardian.

## Operating Context

- Played in dim or ambient living-room lighting, handheld or propped on a desk/stand next to the PS5, with tablet Wi-Fi turned completely OFF.
- Served offline from `http://127.0.0.1:47900` by `tablet_usb_mux` on the tablet (and reachable on desktop via `adb forward tcp:47900 tcp:47900` or during host USB simulator verification).
- Works alongside Moonlight pointing at `127.0.0.1` (`TCP 47984, 47989, 48010`; `UDP 47998, 47999, 48000, 48002, 48010`).

## Capabilities and Constraints

- Live telemetry over SSE (`/api/stream`, 500 ms push) with polling fallback (`/api/status`).
- Controls: run 50-packet RTT probe burst (`POST /api/probe`), reset telemetry counters (`POST /api/reset-stats`), force USB session re-handshake (`POST /api/reconnect`), download diagnostic JSON (`GET /api/diagnostics`), copy `127.0.0.1` host address, and launch Moonlight (`moonlight://`).
- Must run 100% offline with zero network calls, zero external fonts, zero third-party JS/CSS.
- **Verified on physical tablet ↔ Linux USB-C hardware:** Redmi Pad Pro (`2405CRPFDG`, `a600000.dwc3`) ↔ Linux `libusb-1.0` tests passed (Rung 1 `356.37 Mbps` 15 s soak + `200/200` RTT `p50=195 µs`, Rung 2 mux TCP SHA-256 + `50/50` RTT `p50=354 µs`, guardian `SIGINT` restore).
- **Still pending physical PS5 hardware (never fabricate):** 5-minute PS5 `ugen` soak, TV-less `Avcap2` check (`rc=0x81950009`), physical PS5 hot-unplug recovery, and 240 fps optical glass-to-glass latency. Host simulator runs must be labeled clearly as `sim-usb` mode.

## Evidence on Hand

- `common/ps5disp_proto.h`, `common/ps5disp_crc32.c`, `common/ps5disp_mux.h/.c`: verified wire framing, IEEE 802.3 CRC-32, ZLP-avoidance batching, and 4-lane priority scheduler.
- `tablet/ffs_gadget.h/.c`, `tablet/ffs_aio.h/.c`, `tablet/tablet_usb_mux.c`, `ps5/ps5_usb.h/.c`, `ps5/ps5_usb_mux.c`: cross-built for PS5 (`prospero-clang`) and Android aarch64 (NDK r27).
- Verified on physical tablet ↔ Linux USB-C: Redmi Pad Pro (`2405CRPFDG`, Android `16`, kernel `5.10.246`, `a600000.dwc3`) Rung 1 soak (`356.37 Mbps`, `200/200` RTT `p50=195 µs`) and Rung 2 mux (`50/50` RTT `p50=354 µs`, TCP SHA-256, `SIGINT` restore).
- Absence to never fabricate: physical PS5 `ugen` 5-minute soak, TV-less `Avcap2` check (`rc=0x81950009`), physical PS5 hot-unplug recovery, and 240 fps optical glass-to-glass latency.

## Product Principles

- Operate first: someone checking whether their cable link is healthy before playing should read state, throughput, RTT p95, drops, and active ports in two seconds.
- Zero-network honesty: clearly separate live USB hardware from `sim-usb` host simulation, and name exact fault + recovery action whenever the link drops or sits idle.
- Low-glare couch legibility: high contrast without harsh white washout in dim rooms, crisp tabular numerals on every live metric, responsive across tablet landscape, tablet portrait, and desktop widths.
- Direct recovery without clutter: inline confirmation for session re-handshake (no modal interruptions), filterable port and event tables, and one-click diagnostic export.
