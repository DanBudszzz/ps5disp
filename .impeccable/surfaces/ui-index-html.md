---
version: 1
slug: "ui-index-html"
primary_target: "ui/index.html"
related_targets: ["ui/styles.css","ui/app.js"]
---

# Surface Brief: ps5disp Operator Console

- **Target:** `ui/index.html` (`ui/styles.css`, `ui/app.js`, bundled into `tablet/ui_bundle.h`)
- **Mode:** `operate`
- **Platform:** `web` (offline-first, served by `tablet_usb_mux` on `127.0.0.1:47900`)
- **Audience & Job:** Single-cable PS5/tablet owner checking link health, throughput headroom, 20 ms latency budget, per-port Sunshine/Moonlight flows, and USB recovery before or between play sessions with Wi-Fi OFF.
- **Constraints:** Zero external CDNs, fonts, or JS frameworks. All telemetry must clearly distinguish `sim-usb` host simulation from live USB hardware. No modal interruptions.

## Direction contract

- **THESIS:** A calibrated night-room operational console for a single USB-C display bridge that foregrounds cable health, 20 ms glass-to-glass budget headroom, and live Sunshine/Moonlight port flow state instead of decorative card grids or terminal-costume chrome.
- **OWN-WORLD:** Deep navy-slate ground (`#0d121d`) with a cooler elevated layer (`#141b2b`), hairline borders (`#243047`), chalk-white ink (`#e8edf6`), cool-slate secondary ink (`#9aa8c2`), calibrated cobalt (`#5590f5`) for primary data flow and selection, emerald (`#34cc96`) for healthy link state, night-vision amber (`#efb04b`) for RTT and onset annotations, and coral (`#ee6565`) for faults. System sans carries all headings and controls; monospace with `tabular-nums` is reserved strictly for ports, bytes, latencies, epochs, and timestamps.
- **STORY:** Within two seconds the operator confirms whether the PS5-to-tablet USB link is connected (and whether it is live hardware or `sim-usb`), sees active Mbps and RTT p95 against the 20 ms budget, inspects any of the 8 multiplexed ports with live filter/sort controls, and triggers RTT probes, counter resets, session re-handshakes, diagnostic exports, or Moonlight launch without leaving the screen.
- **FIRST VIEWPORT:** Compact top shell bar (product identity, live link state badge, `sim-usb`/hardware indicator, UDC/config slot, uptime, epoch, and primary actions: RTT Probe, Launch Moonlight, Copy `127.0.0.1`, Export JSON, Reconnect with inline confirm) over a two-column workspace: primary column holds the bidirectional cable flow + 20 ms latency-budget rail and the 60 s onset-marked dual-series Canvas chart (Mbps + RTT p95 µs); secondary summary strip displays key integrity counters (batches, errors, video drops, ZLP pads) inline; below sit the filterable/sortable 8-row Port Matrix table and severity-filterable Event Log.
- **FORM:** Candidate 3 (calibrated deep indigo-slate broadcast monitor wall), `seed:20dbf3449fa0f9f1`. Raised by declined challengers: night-vision amber-on-navy annotation discipline (`notation-diagram-systems-star-atlas`), crisp 1px rule alignment and square state clarity (`rw-centre-rail-reference-setting`), and strict numeric deltas with zero unmeaningful ornament (`operate-b-exposure-record-zone-sheets`).
- **FINISH:** unreviewed and undocumented is unfinished; this build ends with the finish review, the verdict, DESIGN.md, and every shipping raster carrying its provenance
