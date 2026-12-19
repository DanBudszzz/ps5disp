---
name: ps5disp Operator Console
description: Low-glare offline monitoring and recovery console for a single-cable PS5-to-tablet USB-C display bridge.
colors:
  midnight-ground: "#0d121d"
  slate-surface: "#141b2b"
  slate-control: "#1b2438"
  slate-hover: "#212c44"
  rule-hairline: "#253149"
  rule-strong: "#334361"
  chalk-ink: "#e8edf6"
  cool-muted: "#9aa8c2"
  cool-dim: "#7f8ea9"
  signal-cobalt: "#5590f5"
  signal-emerald: "#34cc96"
  night-amber: "#efb04b"
  fault-coral: "#ee6565"
typography:
  display:
    fontFamily: "system-ui, -apple-system, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif"
    fontSize: "20px"
    fontWeight: 700
    lineHeight: 1.1
    letterSpacing: "-0.025em"
  heading:
    fontFamily: "system-ui, -apple-system, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif"
    fontSize: "15.5px"
    fontWeight: 650
    lineHeight: 1.3
    letterSpacing: "-0.012em"
  body:
    fontFamily: "system-ui, -apple-system, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif"
    fontSize: "14px"
    fontWeight: 400
    lineHeight: 1.45
  label:
    fontFamily: "system-ui, -apple-system, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif"
    fontSize: "12.5px"
    fontWeight: 600
    lineHeight: 1.3
  data-mono:
    fontFamily: "ui-monospace, 'SFMono-Regular', Menlo, Monaco, Consolas, 'Liberation Mono', monospace"
    fontSize: "12.5px"
    fontWeight: 600
    lineHeight: 1.4
    fontFeature: "tnum"
rounded:
  xs: "3px"
  sm: "4px"
  control: "5px"
  panel: "6px"
spacing:
  xs: "4px"
  sm: "8px"
  md: "12px"
  lg: "16px"
components:
  button-primary:
    backgroundColor: "{colors.signal-cobalt}"
    textColor: "{colors.midnight-ground}"
    rounded: "{rounded.control}"
    padding: "0 11px"
    height: "32px"
  button-primary-hover:
    backgroundColor: "#6da1fa"
    textColor: "{colors.midnight-ground}"
  button-default:
    backgroundColor: "{colors.slate-control}"
    textColor: "{colors.chalk-ink}"
    rounded: "{rounded.control}"
    padding: "0 11px"
    height: "32px"
  button-danger:
    backgroundColor: "{colors.fault-coral}"
    textColor: "#160707"
    rounded: "{rounded.control}"
    padding: "0 11px"
    height: "32px"
  button-danger-hover:
    backgroundColor: "#f47c7c"
    textColor: "#160707"
  status-pill-connected:
    backgroundColor: "rgba(52, 204, 150, 0.14)"
    textColor: "#82e8c3"
    rounded: "{rounded.sm}"
    padding: "4px 10px"
  panel:
    backgroundColor: "{colors.slate-surface}"
    textColor: "{colors.chalk-ink}"
    rounded: "{rounded.panel}"
    padding: "14px 16px"
---

# Design System: ps5disp Operator Console

## Overview

**Creative North Star: "Calibrated Night-Room Monitor Wall"**

The `ps5disp` Operator Console is built for a dim living-room scene where the operator checks a single USB-C cable link between a PS5 and a rooted Android tablet with Wi-Fi completely OFF. Rather than adopting bright white dashboards or noisy terminal costumes, it grounds the screen in a low-glare deep navy-slate shell with restrained tonal layering, crisp one-pixel hairlines, and high-contrast semantic state accents drawn from broadcast monitoring and night-vision star charts.

Every surface decision prioritizes two-second operational clarity: can I play right now, is `sim-usb` simulation or live hardware running, how much of the 20 ms glass-to-glass budget does USB RTT p95 consume, and which of the 8 Sunshine/Moonlight ports are actively passing bytes? Visual ornament is excluded so live figures, onset event markers, and direct recovery controls stay immediately scannable across desktop, tablet landscape, and phone widths.

**Key Characteristics:**
- Low-glare midnight navy-slate ground (`#0d121d`) layered cleanly against cool slate panels (`#141b2b`) and interactive controls (`#1b2438`).
- Strict semantic signal colors: cobalt for primary RX data/actions, emerald for healthy active links and TX input, night-vision amber for RTT latency and chart onset markers, and coral for errors or destructive resets.
- Zero external dependencies: system sans for structure and UI controls, system monospace with `tabular-nums` reserved strictly for measurements, ports, epochs, and timestamps.
- Crisp 1px ruling and square-edged technical precision (3px–6px radii) with no decorative glass blur, gradient text, or modal dialogs.

## Colors

A restrained dark navy-slate palette anchored by four functional signal colors that appear only when carrying live operational meaning.

### Primary
- **Signal Cobalt** (`#5590f5`): Primary action button (`Run RTT Probe`), RX (PS5 → Tablet) video/data flow bar and chart series, active filter tab tint, keyboard focus ring, and INFO event tag.

### Secondary
- **Signal Emerald** (`#34cc96`): Connected link pill, TX (Tablet → PS5) input/control flow bar and chart series, healthy USB RTT budget fill (≤4 ms), RT priority lane badge, and active port state.
- **Night Amber** (`#efb04b`): Waiting/reconnecting link state, `sim-usb` host-simulation badge, RTT p95 series and readout, chart vertical onset markers (`reconnect` / `drop`), moderate RTT warning (4–10 ms), backpressure drop warnings, and WARN log level.

### Tertiary
- **Fault Coral** (`#ee6565`): Disabled link state, destructive session re-handshake confirmation, critical RTT (>10 ms), frame/USB error counts, and ERROR log level.

### Neutral
- **Midnight Ground** (`#0d121d`): Outer page canvas, recessed cable rail, chart plot field, table container, and event log well.
- **Slate Surface** (`#141b2b`): Top bar and operational workspace panels.
- **Slate Control** (`#1b2438`): Secondary buttons, unselected tags, and empty progress tracks.
- **Slate Hover** (`#212c44`): Button hover and table row hover highlight.
- **Rule Hairline** (`#253149`): Primary 1px structural border separating panels, table rows, and list items.
- **Rule Strong** (`#334361`): Interactive control borders, segmented tab outer frame, and scrollbar thumb.
- **Chalk Ink** (`#e8edf6`): Primary headings, body copy, and live readout values.
- **Cool Muted** (`#9aa8c2`): Secondary labels, table headers, unit legends, and muted metadata (≥7:1 contrast on `#141b2b`).
- **Cool Dim** (`#7f8ea9`): Idle dots and timestamps where lower visual emphasis is appropriate.

### Named Rules
**The Earned Signal Rule.** Saturated cobalt, emerald, amber, and coral carry meaning — direction, lane, severity, or active state — never decorative chrome or static background washes.

**The Sim-Honesty Rule.** Host simulation (`sim-usb`) always renders in amber to stay unmistakably distinct from live physical USB hardware.

## Typography

**Display / Body / Control Font:** `system-ui, -apple-system, "Segoe UI", Roboto, "Helvetica Neue", Arial, sans-serif` — ships natively with zero remote font requests for 100% offline reliability on the Redmi Pad Pro.
**Data-Mono Font:** `ui-monospace, "SFMono-Regular", Menlo, Monaco, Consolas, "Liberation Mono", monospace` with `font-variant-numeric: tabular-nums` — keeps rapidly updating Mbps, µs, byte counters, and timestamps aligned with zero layout jitter.

### Hierarchy
- **Display (`20px`, weight `700`, `-0.025em`, `1.1` line-height):** Product wordmark (`ps5disp`) in the top bar; maintains a `1.29:1` step above panel headings.
- **Heading (`15.5px`, weight `650`, `-0.012em`, `1.3` line-height):** Section headings inside each workspace panel (`Signal Path and 20 ms Budget`, `Link Integrity`, `60-Second Throughput and RTT History`, `Sunshine and Moonlight Port Matrix`, `Session and Fault Log`); maintains a `1.29:1` step above `12px` metadata labels.
- **Body (`14px`, weight `400`, `1.45` line-height):** Base document text and inline notices.
- **Label (`12px–12.5px`, weight `600`, `1.3` line-height):** Table headers, badge tags, scale endpoints, and integrity labels — strictly `≥12px` everywhere for tablet readability.
- **Data-Mono (`12px–13px`, weight `600`, `tabular-nums`):** Numeric metrics, USB addresses, ports, flow counts, packet totals, epochs, and timestamps.

### Named Rules
**The Data-Only Mono Rule.** Monospace is reserved for measurements, ports, identifiers, and timestamps — never used as a retro costume for headings or buttons.

## Layout

Single centered shell (`max-width: 1480px`, `12px 16px 20px` outer padding, `12px` vertical/grid gap) built around a compact top shell bar over a responsive CSS Grid workspace:
- **Desktop (`>1020px`):** Two-column upper band (`minmax(0, 1.65fr) minmax(300px, 0.95fr)`) pairing Signal Path & 20 ms Budget with Link Integrity, followed by full-width (`grid-column: 1 / -1`) bands for the 60-Second Chart, Port Matrix, and Session/Fault Log.
- **Tablet / Narrow (`≤1020px`):** Workspace collapses cleanly to a single column (`minmax(0, 1fr)`).
- **Phone / Portrait (`≤760px`):** Outer padding tightens (`8px 10px 16px`), cable-rail endpoint nodes stack vertically with left-aligned metadata, and the Port Matrix scrolls smoothly inside `.table-scroll` (`min-width: 720px`) with inset padding (`6px 10px`).

## Elevation & Depth

Flat tonal layering with zero drop shadows or decorative blur. Depth comes strictly from three background steps (`#0d121d` recessed wells → `#141b2b` primary panels → `#1b2438` interactive controls) separated by crisp 1px hairlines (`#253149` / `#334361`).

## Shapes

Compact geometric rounding keeps the surface technical and crisp without feeling boxy or cartoonish:
- Panels and inline notices: gently squared edges (`6px` radius).
- Buttons, segmented tab containers, brand mark, and cable rail: subtle control corners (`5px` radius).
- Status pills, endpoint nodes, chart well, table wrapper, and event log: tight inner corners (`4px` radius).
- Priority lane and port state tags: precision chip corners (`3px` radius).

## Components

- **Buttons (Primary, Default, Quiet, Danger-Outline, Danger):** Fixed `32px` height, `0 11px` padding, `5px` radius, `12.5px` weight `550–650`, authored 15px stroke SVG icons (`1.7px` stroke, round caps). Explicit hover, active, disabled (`opacity: 0.55`), and `2px` cobalt `:focus-visible` states; `.btn-danger:hover` uses `#f47c7c` with `#160707` text to maintain high contrast.
- **State Pills & Mode Tag:** Compact `4px`-radius bordered indicators (`connected` emerald, `waiting`/`reconnecting` amber, `disabled` coral) paired with an amber `sim-usb (Host Sim)` or neutral `Live USB` tag.
- **Bidirectional Cable Rail & 20 ms Budget Bar (Signature Component):** Recessed `#0d121d` horizontal track linking `PS5 Host` and `Tablet Gadget` with live RX (`#5590f5`) and TX (`#34cc96`) fill bars scaled to the active USB speed ceiling (`340 Mbps` HS / `2000 Mbps` SS), paired with a 20 ms glass-to-glass budget bar showing exact USB RTT p95 share shifting emerald → amber (>4 ms) → coral (>10 ms).
- **60-Second Dual-Series Canvas Chart:** High-DPI (`devicePixelRatio` capped at `2`) Canvas plot rendering RX Mbps, TX Mbps, RTT p95 µs, dashed amber vertical onset markers labeled inline (`connected`, `reconnect`, `disconnect`, `drop`), and a centered empty-state message before the first sample arrives.
- **Segmented Filter Tabs & Sortable Port Matrix:** Bordered segmented `role="tablist"` groups (`All / Active / TCP / UDP` and `All / Warn & Error`) over a scrollable 8-row matrix with sortable column headers, lane pills (`Video (L2)`, `RT (L1)`, `TCP (L3)`), and `tabular-nums` alignment.
- **Inline Notices (No Modals):** Full-width bordered banners directly below the top bar for fault recovery messaging, toast notifications, and the inline two-step `Re-Handshake` confirmation (`Confirm Reset` / `Cancel`).

## Do's and Don'ts

### Do:
- **Do** keep all text at `12px` or larger and body/secondary ink contrast at `≥4.5:1` against its actual background surface (including `:hover` states).
- **Do** wrap numeric readouts, ports, timestamps, bytes, and epochs in `.mono` (`font-variant-numeric: tabular-nums`) so live SSE updates never shift columns.
- **Do** label host simulation runs with the amber `sim-usb (Host Sim)` tag and never present simulator throughput as physical USB hardware numbers.
- **Do** use authored inline stroke SVGs matching `1.6–1.7px` weight and `stroke-linecap="round"`.
- **Do** honor `prefers-reduced-motion: reduce` by disabling CSS transitions on interactive controls and bars.

### Don't:
- **Don't** add external CDN links, remote webfonts, or third-party JS/CSS dependencies — everything must bundle into `tablet/ui_bundle.h` and work offline.
- **Don't** introduce kickers/eyebrows above headings, numbered section prefixes (`01 / 02`), gradient text, decorative glassmorphism, or one-sided colored border bars on rounded boxes.
- **Don't** block operational recovery with modal dialogs; use inline confirmation strips directly beneath the action bar.
- **Don't** render Unicode emojis as UI icons.
- **Don't** add flush borders with zero inner inset around dense tables or nested card grids.
