(function () {
  "use strict";

  const state = {
    data: null,
    portFilter: "all",
    evFilter: "all",
    sortKey: "port",
    sortAsc: true,
    sse: null,
    pollTimer: null,
    toastTimer: null,
  };

  const $ = (id) => document.getElementById(id);

  function fmtBytes(n) {
    const v = Number(n || 0);
    if (v >= 1024 * 1024 * 1024) return (v / (1024 * 1024 * 1024)).toFixed(2) + " GiB";
    if (v >= 1024 * 1024) return (v / (1024 * 1024)).toFixed(2) + " MiB";
    if (v >= 1024) return (v / 1024).toFixed(1) + " KiB";
    return v.toFixed(0) + " B";
  }

  function fmtUptime(sec) {
    const s = Math.max(0, Math.floor(Number(sec || 0)));
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const rem = s % 60;
    if (h > 0) return h + "h " + m + "m " + rem + "s";
    if (m > 0) return m + "m " + rem + "s";
    return rem + "s";
  }

  function fmtTime(ms) {
    if (!ms) return "--:--:--";
    const d = new Date(ms);
    const p = (x) => String(x).padStart(2, "0");
    return p(d.getHours()) + ":" + p(d.getMinutes()) + ":" + p(d.getSeconds());
  }

  function showToast(text, ms) {
    const el = $("toast");
    $("toast-text").textContent = text;
    el.hidden = false;
    clearTimeout(state.toastTimer);
    state.toastTimer = setTimeout(() => {
      el.hidden = true;
    }, ms || 3000);
  }

  function setText(id, val) {
    const el = $(id);
    if (el) el.textContent = val;
  }

  function renderHeader(d) {
    const link = d.link || {};
    const pill = $("link-pill");
    const st = link.state || "waiting";
    pill.setAttribute("data-state", st);
    const labels = {
      connected: "Connected",
      waiting: "Waiting",
      reconnecting: "Reconnecting",
      disabled: "Disabled",
    };
    setText("link-label", labels[st] || st);

    const modeTag = $("mode-tag");
    if (link.sim_mode) {
      modeTag.textContent = "sim-usb (Host Sim)";
      modeTag.classList.add("is-sim");
      setText("footer-honesty", "Running on host sim-usb bridge — physical PS5/tablet soak gates remain pending.");
    } else {
      modeTag.textContent = "Live USB";
      modeTag.classList.remove("is-sim");
      setText("footer-honesty", "Live FunctionFS bridge telemetry — confirm 5-minute soak & 240 fps glass-to-glass on hardware.");
    }

    setText(
      "hw-meta",
      "FF:55:01 · " + (link.udc || "udc pending") + " · " + (link.config_link || "slot pending")
    );
    setText("top-epoch", String(link.session_epoch || 0));
    setText("top-uptime", fmtUptime(link.uptime_s));

    const banner = $("fault-banner");
    if (st === "connected") {
      banner.hidden = true;
    } else {
      banner.hidden = false;
      if (st === "reconnecting") {
        setText("fault-title", "USB link dropped — auto-reconnecting");
        setText("fault-detail", "Check the USB-C cable at the PS5 front port. Mux retries automatically every 150–200 ms.");
      } else if (st === "disabled") {
        setText("fault-title", "USB interface disabled by host");
        setText("fault-detail", "Ensure ps5_usb_mux.elf is running on the PS5 and wait for re-enumeration.");
      } else {
        setText("fault-title", "Waiting for PS5 USB host");
        setText("fault-detail", "Plug the tablet into the PS5 front USB-C port and deploy ps5_usb_mux.elf on port 9021.");
      }
    }
  }

  function renderFlowAndBudget(d) {
    const link = d.link || {};
    const tp = d.throughput || {};
    const lat = d.latency || {};
    const ps5 = d.ps5 || {};

    setText("speed-summary", "USB speed: " + (link.usb_speed || "unknown"));
    setText("ps5-host-info", (ps5.target_host || "127.0.0.1") + (ps5.connected ? " · peer online" : " · peer idle"));
    setText("ps5-flows", (ps5.active_tcp || 0) + " TCP · " + (ps5.active_udp || 0) + " UDP");

    const rxMbps = Number(tp.rx_mbps || 0);
    const txMbps = Number(tp.tx_mbps || 0);
    const ceiling = link.usb_speed === "super" ? 2000 : 340;
    $("pipe-rx-fill").style.width = Math.min(100, (rxMbps / ceiling) * 100).toFixed(1) + "%";
    $("pipe-tx-fill").style.width = Math.min(100, (txMbps / ceiling) * 100).toFixed(1) + "%";
    setText("rate-rx", rxMbps.toFixed(2) + " Mbps");
    setText("rate-tx", txMbps.toFixed(2) + " Mbps");

    setText("tablet-udc-info", link.udc || "UDC pending");
    setText(
      "tablet-gadget-meta",
      "slot " + (link.config_link || "pending") + " · wakelock " + (link.wakelock ? "on" : "off")
    );

    const budgetMs = Number(lat.budget_ms || 20.0);
    const p95Ms = Number(lat.rtt_p95_us || 0) / 1000.0;
    if (Number(lat.samples || 0) > 0) {
      setText(
        "budget-readout",
        "p50 " + lat.rtt_p50_us + " µs · p95 " + lat.rtt_p95_us + " µs · p99 " + lat.rtt_p99_us + " µs · max " + lat.rtt_max_us + " µs"
      );
      const pct = Math.min(100, (p95Ms / budgetMs) * 100);
      const fill = $("budget-usb-fill");
      fill.style.width = Math.max(1.5, pct).toFixed(1) + "%";
      fill.style.background = p95Ms > 10 ? "var(--coral)" : p95Ms > 4 ? "var(--amber)" : "var(--emerald)";
      setText(
        "budget-share",
        "USB p95: " + p95Ms.toFixed(2) + " ms (" + pct.toFixed(1) + "% of 20 ms budget)"
      );
    } else {
      setText("budget-readout", "p50 — · p95 — · p99 — · max —");
      $("budget-usb-fill").style.width = "0%";
      setText("budget-share", "USB p95 share: waiting for ping samples");
    }

    const probeBtn = $("btn-probe");
    if (lat.probe_state === "running") {
      probeBtn.disabled = true;
      setText("probe-status", "Running: " + (lat.probe_ok || 0) + "/" + (lat.probe_target || 50) + " replied (" + (lat.probe_sent || 0) + " sent)");
    } else {
      probeBtn.disabled = (link.state !== "connected");
      if (lat.probe_state === "done") {
        setText(
          "probe-status",
          "Last burst: " + (lat.probe_ok || 0) + "/" + (lat.probe_target || 50) +
          " ok · p50 " + lat.probe_p50_us + " µs · p95 " + lat.probe_p95_us +
          " µs · p99 " + lat.probe_p99_us + " µs · max " + lat.probe_max_us + " µs"
        );
      } else {
        setText("probe-status", "Idle — click Run RTT Probe to send a 50-packet jitter burst.");
      }
    }
  }

  function renderIntegrity(d) {
    const tp = d.throughput || {};
    const ig = d.integrity || {};
    const ps5 = d.ps5 || {};
    const link = d.link || {};

    setText("reconnect-count", (link.reconnects || 0) + " reconnects");
    setText("m-peak-rx", Number(tp.peak_rx_mbps || 0).toFixed(2) + " Mbps");
    setText("m-peak-tx", Number(tp.peak_tx_mbps || 0).toFixed(2) + " Mbps");
    setText("m-total-bytes", fmtBytes(tp.total_tx_bytes) + " / " + fmtBytes(tp.total_rx_bytes));
    setText("m-batches", (ig.batches_tx || 0) + " / " + (ig.batches_rx || 0));
    setText("m-zlp", String(ig.zlp_pads || 0));

    const drops = Number(ig.video_drops_backpressure || 0);
    const dropsEl = $("m-drops");
    dropsEl.textContent = String(drops);
    dropsEl.className = "mono" + (drops > 0 ? " is-warn" : "");

    const ferr = Number(ig.frame_errors || 0);
    const ferrEl = $("m-frame-err");
    ferrEl.textContent = String(ferr);
    ferrEl.className = "mono" + (ferr > 0 ? " is-err" : "");

    const uerrT = Number(ig.usb_errors || 0);
    const uerrP = Number(ps5.usb_errors || 0);
    const uerrEl = $("m-usb-err");
    uerrEl.textContent = uerrT + " / " + uerrP;
    uerrEl.className = "mono" + ((uerrT + uerrP) > 0 ? " is-err" : "");
  }

  function renderChart(d) {
    const canvas = $("history-chart");
    const empty = $("chart-empty");
    const hist = (d.throughput && d.throughput.history) || [];
    if (!hist.length) {
      empty.hidden = false;
      const ctx0 = canvas.getContext("2d");
      ctx0.clearRect(0, 0, canvas.width, canvas.height);
      return;
    }
    empty.hidden = true;

    const dpr = Math.min(2, window.devicePixelRatio || 1);
    const cssW = canvas.parentElement.clientWidth || 800;
    const cssH = 220;
    if (canvas.width !== Math.round(cssW * dpr) || canvas.height !== Math.round(cssH * dpr)) {
      canvas.width = Math.round(cssW * dpr);
      canvas.height = Math.round(cssH * dpr);
    }
    const ctx = canvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, cssW, cssH);

    const padL = 56;
    const padR = 62;
    const padT = 28;
    const padB = 26;
    const plotW = Math.max(40, cssW - padL - padR);
    const plotH = Math.max(40, cssH - padT - padB);

    let maxMbpsRaw = 0.2;
    let maxRtt = 200;
    for (const pt of hist) {
      if (pt.rx_mbps > maxMbpsRaw) maxMbpsRaw = pt.rx_mbps;
      if (pt.tx_mbps > maxMbpsRaw) maxMbpsRaw = pt.tx_mbps;
      if (pt.rtt_p95_us > maxRtt) maxRtt = pt.rtt_p95_us;
    }
    const mbpsSteps = [0.5, 1, 2, 5, 10, 20, 40, 80, 160, 240, 320, 400, 800, 1600, 2400];
    let maxMbps = mbpsSteps[mbpsSteps.length - 1];
    for (const s of mbpsSteps) {
      if (s >= maxMbpsRaw * 1.2) {
        maxMbps = s;
        break;
      }
    }
    maxRtt = Math.ceil((maxRtt * 1.25) / 100) * 100;

    // Horizontal gridlines
    ctx.strokeStyle = "#1f2a40";
    ctx.lineWidth = 1;
    ctx.font = "11px ui-monospace, Menlo, Consolas, monospace";

    // Axis titles cleanly above plot area (zero overlap with top tick)
    ctx.fillStyle = "#8a99b5";
    ctx.textAlign = "right";
    ctx.fillText("Mbps", padL - 8, 13);
    ctx.fillStyle = "#c99f5c";
    ctx.textAlign = "left";
    ctx.fillText("RTT p95", padL + plotW + 8, 13);

    for (let i = 0; i <= 4; ++i) {
      const y = padT + (plotH * i) / 4;
      ctx.beginPath();
      ctx.moveTo(padL, y + 0.5);
      ctx.lineTo(padL + plotW, y + 0.5);
      ctx.stroke();

      const mbpsVal = (maxMbps * (4 - i)) / 4;
      ctx.fillStyle = "#8a99b5";
      ctx.textAlign = "right";
      ctx.fillText(maxMbps < 5 ? mbpsVal.toFixed(1) : mbpsVal.toFixed(0), padL - 8, y + 4);

      const rttVal = (maxRtt * (4 - i)) / 4;
      ctx.fillStyle = "#b89152";
      ctx.textAlign = "left";
      ctx.fillText(
        rttVal >= 1000 ? (rttVal / 1000).toFixed(1) + "ms" : rttVal.toFixed(0) + "µs",
        padL + plotW + 8,
        y + 4
      );
    }

    const xAt = (i) =>
      hist.length === 1 ? padL + plotW : padL + (i / (hist.length - 1)) * plotW;

    // Onset vertical markers with collision-free row staggering
    const rowRightEdge = [-1000, -1000, -1000];
    for (let i = 0; i < hist.length; ++i) {
      const ev = hist[i].event;
      if (!ev) continue;
      const x = Math.round(xAt(i)) + 0.5;
      ctx.strokeStyle = "rgba(239, 176, 75, 0.72)";
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.moveTo(x, padT);
      ctx.lineTo(x, padT + plotH);
      ctx.stroke();
      ctx.setLineDash([]);

      const tw = ctx.measureText(ev).width;
      const alignRight = x + 6 + tw > padL + plotW;
      const lx = alignRight ? x - 5 - tw : x + 5;
      let row = -1;
      for (let r = 0; r < 3; ++r) {
        if (lx > rowRightEdge[r] + 8) {
          row = r;
          break;
        }
      }
      if (row >= 0) {
        const ly = padT + 12 + row * 15;
        ctx.fillStyle = "rgba(13, 18, 29, 0.88)";
        ctx.fillRect(lx - 3, ly - 10, tw + 6, 13);
        ctx.fillStyle = "#efb04b";
        ctx.textAlign = "left";
        ctx.fillText(ev, lx, ly);
        rowRightEdge[row] = lx + tw;
      }
    }

    function drawSeries(getter, maxVal, color, lineWidth) {
      ctx.strokeStyle = color;
      ctx.lineWidth = lineWidth;
      ctx.beginPath();
      for (let i = 0; i < hist.length; ++i) {
        const x = xAt(i);
        const y = padT + plotH - Math.min(1, getter(hist[i]) / maxVal) * plotH;
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
    }

    drawSeries((p) => p.rx_mbps, maxMbps, "#5590f5", 2);
    drawSeries((p) => p.tx_mbps, maxMbps, "#34cc96", 1.75);
    drawSeries((p) => p.rtt_p95_us, maxRtt, "#efb04b", 1.5);

    // X-axis endpoints
    ctx.fillStyle = "#7f8ea9";
    ctx.textAlign = "left";
    ctx.fillText(hist[0].t + "s", padL, cssH - 7);
    ctx.textAlign = "right";
    ctx.fillText(hist[hist.length - 1].t + "s", padL + plotW, cssH - 7);
  }

  function renderPorts(d) {
    const tbody = $("ports-tbody");
    let rows = ((d.ports) || []).slice();
    if (state.portFilter === "active") {
      rows = rows.filter((p) => p.active_flows > 0 || p.tx_pkts > 0 || p.rx_pkts > 0);
    } else if (state.portFilter === "TCP" || state.portFilter === "UDP") {
      rows = rows.filter((p) => p.proto === state.portFilter);
    }

    const dir = state.sortAsc ? 1 : -1;
    rows.sort((a, b) => {
      let va = a[state.sortKey];
      let vb = b[state.sortKey];
      if (state.sortKey === "pkts") {
        va = (a.tx_pkts || 0) + (a.rx_pkts || 0);
        vb = (b.tx_pkts || 0) + (b.rx_pkts || 0);
      }
      if (typeof va === "string") return va.localeCompare(vb) * dir;
      return ((Number(va) || 0) - (Number(vb) || 0)) * dir;
    });

    if (!rows.length) {
      tbody.innerHTML = '<tr><td colspan="9" class="empty-cell">No ports match this filter yet.</td></tr>';
      return;
    }

    const html = rows
      .map((p) => {
        const laneCls = p.lane && p.lane.indexOf("Video") === 0
          ? "lane-tag lane-video"
          : p.lane && p.lane.indexOf("RT") === 0
            ? "lane-tag lane-rt"
            : "lane-tag";
        const stCls = p.state === "active"
          ? "port-state is-active"
          : p.state === "seen"
            ? "port-state is-seen"
            : "port-state";
        const pkts = (p.tx_pkts || 0) + (p.rx_pkts || 0);
        return (
          "<tr>" +
          '<td class="mono"><strong>' + p.port + "</strong></td>" +
          '<td class="mono">' + p.proto + "</td>" +
          "<td>" + escapeHtml(p.role) + "</td>" +
          '<td><span class="' + laneCls + '">' + escapeHtml(p.lane) + "</span></td>" +
          '<td class="num mono">' + (p.active_flows || 0) + "</td>" +
          '<td class="num mono">' + fmtBytes(p.tx_bytes) + "</td>" +
          '<td class="num mono">' + fmtBytes(p.rx_bytes) + "</td>" +
          '<td class="num mono">' + pkts + "</td>" +
          '<td><span class="' + stCls + '">' + escapeHtml(p.state) + "</span></td>" +
          "</tr>"
        );
      })
      .join("");
    tbody.innerHTML = html;
  }

  function escapeHtml(s) {
    return String(s || "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function renderEvents(d) {
    const el = $("event-list");
    let evs = ((d.events) || []).slice().reverse();
    if (state.evFilter === "issues") {
      evs = evs.filter((e) => e.level === "WARN" || e.level === "ERROR");
    }
    if (!evs.length) {
      el.innerHTML =
        '<div class="empty-cell">' +
        (state.evFilter === "issues"
          ? "No warnings or errors recorded."
          : "No events recorded yet.") +
        "</div>";
      return;
    }
    el.innerHTML = evs
      .map(
        (e) =>
          '<div class="event-item">' +
          '<span class="ev-time mono">' + fmtTime(e.ts_ms) + "</span>" +
          '<span class="ev-lvl ' + escapeHtml(e.level) + '">' + escapeHtml(e.level) + "</span>" +
          '<span class="ev-msg">' + escapeHtml(e.msg) + "</span>" +
          "</div>"
      )
      .join("");
  }

  function renderAll(d) {
    state.data = d;
    renderHeader(d);
    renderFlowAndBudget(d);
    renderIntegrity(d);
    renderChart(d);
    renderPorts(d);
    renderEvents(d);
  }

  async function fetchStatus() {
    try {
      const r = await fetch("/api/status", { cache: "no-store" });
      if (!r.ok) throw new Error("HTTP " + r.status);
      renderAll(await r.json());
    } catch (_e) {
      setText("sse-state", "offline");
    }
  }

  function startStream() {
    if (state.sse) {
      state.sse.close();
      state.sse = null;
    }
    if (typeof EventSource === "function") {
      const es = new EventSource("/api/stream");
      state.sse = es;
      es.addEventListener("open", () => {
        setText("sse-state", "live SSE");
        if (state.pollTimer) {
          clearInterval(state.pollTimer);
          state.pollTimer = null;
        }
      });
      es.addEventListener("status", (ev) => {
        try {
          renderAll(JSON.parse(ev.data));
        } catch (_err) {
          /* ignore malformed event */
        }
      });
      es.addEventListener("error", () => {
        setText("sse-state", "polling");
        if (!state.pollTimer) {
          state.pollTimer = setInterval(fetchStatus, 1000);
        }
      });
    } else {
      setText("sse-state", "polling");
      state.pollTimer = setInterval(fetchStatus, 1000);
    }
  }

  // Controls
  $("btn-probe").addEventListener("click", async () => {
    try {
      const r = await fetch("/api/probe", { method: "POST" });
      const j = await r.json();
      if (!r.ok || !j.ok) {
        showToast(j.error || "Probe failed", 3500);
      } else {
        showToast("Started 50-packet RTT probe burst.", 2500);
        fetchStatus();
      }
    } catch (_e) {
      showToast("Failed to reach tablet_usb_mux.", 3000);
    }
  });

  $("btn-reset").addEventListener("click", async () => {
    try {
      await fetch("/api/reset-stats", { method: "POST" });
      showToast("Telemetry counters reset.", 2500);
      fetchStatus();
    } catch (_e) {
      showToast("Reset failed.", 3000);
    }
  });

  $("btn-reconnect").addEventListener("click", () => {
    $("reconnect-confirm").hidden = false;
  });
  $("btn-reconnect-no").addEventListener("click", () => {
    $("reconnect-confirm").hidden = true;
  });
  $("btn-reconnect-yes").addEventListener("click", async () => {
    $("reconnect-confirm").hidden = true;
    try {
      await fetch("/api/reconnect", { method: "POST" });
      showToast("Session re-handshake requested.", 2800);
      fetchStatus();
    } catch (_e) {
      showToast("Re-handshake request failed.", 3000);
    }
  });

  $("btn-copy-host").addEventListener("click", async () => {
    const val = "127.0.0.1";
    try {
      if (navigator.clipboard && navigator.clipboard.writeText) {
        await navigator.clipboard.writeText(val);
      }
      setText("copy-label", "Copied");
      setTimeout(() => setText("copy-label", "Copy 127.0.0.1"), 1800);
    } catch (_e) {
      showToast("Moonlight host: 127.0.0.1", 3000);
    }
  });

  $("btn-export").addEventListener("click", () => {
    window.location.href = "/api/diagnostics";
  });

  document.querySelectorAll("[data-port-filter]").forEach((btn) => {
    btn.addEventListener("click", () => {
      state.portFilter = btn.getAttribute("data-port-filter");
      document.querySelectorAll("[data-port-filter]").forEach((b) => {
        const on = b === btn;
        b.classList.toggle("active", on);
        b.setAttribute("aria-selected", on ? "true" : "false");
      });
      if (state.data) renderPorts(state.data);
    });
  });

  document.querySelectorAll("[data-ev-filter]").forEach((btn) => {
    btn.addEventListener("click", () => {
      state.evFilter = btn.getAttribute("data-ev-filter");
      document.querySelectorAll("[data-ev-filter]").forEach((b) => {
        const on = b === btn;
        b.classList.toggle("active", on);
        b.setAttribute("aria-selected", on ? "true" : "false");
      });
      if (state.data) renderEvents(state.data);
    });
  });

  document.querySelectorAll(".sort-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      const key = btn.getAttribute("data-sort");
      if (state.sortKey === key) state.sortAsc = !state.sortAsc;
      else {
        state.sortKey = key;
        state.sortAsc = key === "port" || key === "proto" || key === "lane";
      }
      if (state.data) renderPorts(state.data);
    });
  });

  window.addEventListener("resize", () => {
    if (state.data) renderChart(state.data);
  });

  fetchStatus();
  startStream();
})();
