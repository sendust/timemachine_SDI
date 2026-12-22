// TIMEMACHINE operator page. All positions are timeline idx = absolute frame numbers (29.97/s).
//
// Modes (server-side, shared by every client; the server refuses commands in ON AIR):
//   ON AIR  every control locked except the mode switch. Display only.
//   SEARCH  timeline scrub, transport, marks, SCENE strip.
//   + CUED  scheduled start armed (from SEARCH, paused): locked like ON AIR, only TAKE NOW / CANCEL in the
//           yellow bar. tm-playout starts the paused frame at the set time; the server then goes ON AIR.
//
// Scrubbing: while the mouse is down the SDI output does NOT move; the PLAYHEAD pane shows stills from the
// server (I-frames, 2 per second, ~20-50 ms each, cached). On release ONE seek (with play/pause) goes to
// the playout and the exact frame's still covers the pane until the real PGM RETURN has caught up (the
// return path is decode + DeckLink loop + WebRTC: ~0.5-0.8 s). Every jump (marks, GO, SCENE, step) gets
// the same instant still.
import { $, $$, FPS, api, toast, store, fmtClock, fmtDur, parseDelay, parseClock, maskTC, timeOfIdx, idxOfTime } from "./util.js";
import { Preview } from "./preview.js";
import { Scenes } from "./scenes.js";
import { RecPanel } from "./rec.js";
import { Logs } from "./logs.js";

const SPANS = [[300, "5분"], [900, "15분"], [1800, "30분"], [3600, "1시간"], [7200, "2시간"], [10800, "3시간"]];
const S = {
  cfg: null, po: null, poAt: 0, rec: null, sys: null, mon: null,
  mode: null, uiRev: 0, marks: [], span: +store.get("tm.span", 3600), gaps: [], gapsAt: 0,
  holdsHist: [], scrub: null, cue: null, skew: 0, cueKey: "", fired: null,
};
let scenes = null;
const prep = { until: 0, rate: null };   // last "준비 중" (see render)
let recPanel = null;

// ---- positions (interpolated between 5 Hz status updates) --------------------------------------------
const elapsed = () => (performance.now() - S.poAt) / 1000;
const up = () => S.po && S.po.ok;
// The timeline playhead moves FIRST: every operator action aims it at its target at once (drag, click,
// keys, marks, GO); it stands there until the output reports it arrived (or 3 s), then follows the
// output again. The PLAYHEAD video (still, then PGM RETURN) catches up after.
const want = { k: null, at: 0 };
function aim(k) { want.k = Math.round(k); want.at = performance.now(); }
const onAir = () => {
  if (S.scrub?.down) return S.scrub.target;
  if (want.k != null) return want.k;
  return up() ? S.po.src + (S.po.rate ? elapsed() * FPS : 0) : null;
};
const liveIdx = () => (up() ? S.po.live + elapsed() * FPS : idxOfTime(Date.now() / 1000));
const off = () => (up() ? S.po.live_offset || 0 : 0);
const label = k => fmtClock(timeOfIdx(k, off()));
const minD = () => (S.cfg?.playout.min_delay ?? 2) * FPS;
const maxD = () => (S.cfg?.playout.max_delay ?? 7200) * FPS;
const armed = () => !!(S.cue || (up() && S.po.armed_at));
const locked = () => S.mode !== "search" || armed();
const serverNow = () => Date.now() / 1000 + S.skew;
function clamp(k) {
  const live = liveIdx();
  const lo = Math.max(S.po?.oldest || -Infinity, live - maxD());
  const hi = Math.min(live - minD(), (S.po?.edge ?? live) - 1);
  return Math.round(Math.max(lo, Math.min(hi, k)));
}

// ---- commands (the server refuses them in ON AIR; the page also never sends them) ----------------------
async function cmd(verb, arg, then) {
  if (locked()) return lockedToast();
  try {
    await api(`playout/${verb}`, { arg, then });
  } catch (e) {
    toast(`${verb}: ${e.message}`, "err");
  }
}
function seekTo(k, then) {
  k = clamp(k);
  aim(k);
  still.show(k, true);
  return cmd("seek_idx", k, then);
}
let lockT = 0;
function lockedToast() {
  if (performance.now() - lockT > 1500)
    toast(armed() ? "예약 송출 대기 중: 조작이 잠겨 있습니다 (CANCEL 또는 TAKE NOW)" : "ON AIR 모드: 조작이 잠겨 있습니다", "err");
  lockT = performance.now();
}

async function setMode(m) {
  if (m === "search" && !confirm("ON AIR 잠금을 풀고 SEARCH 모드로 전환할까요?\n송출 중이면 조작이 그대로 방송에 나갑니다.")) return;
  try { await api("mode", { mode: m }); } catch (e) { toast(e.message, "err"); }
}

// ---- SSE ------------------------------------------------------------------------------------------------
function connect() {
  const es = new EventSource("/api/v1/events");
  es.addEventListener("config", e => init(JSON.parse(e.data)));
  es.addEventListener("playout", e => {
    const d = JSON.parse(e.data);
    S.po = d;
    S.poAt = performance.now();
    S.skew = d.t - Date.now() / 1000;
    if (S.cue && !d.cue && d.fired && Math.abs(d.fired.target - S.cue.at) < 0.01) S.fired = { ...d.fired, label: S.cue.label, until: d.t + 15 };
    S.cue = d.cue || (d.armed_at ? { at: d.armed_at, idx: d.src, label: "" } : null);
    const key = `${d.mode}|${armed()}`;
    if (want.k != null) {
      const age = S.poAt - want.at;
      if (age > 3000 || (up() && age > 60 && !d.pending && Math.abs(d.src - want.k) <= (d.rate ? 45 : 1))) want.k = null;
    }
    if (key !== S.cueKey) { S.cueKey = key; applyMode(d.mode); }
    if (d.ui_rev !== S.uiRev) { S.uiRev = d.ui_rev; loadMarks(); }
    if (up()) S.holdsHist.push([S.poAt, d.holds, d.underruns]);
    while (S.holdsHist.length && S.poAt - S.holdsHist[0][0] > 3000) S.holdsHist.shift();
  });
  es.addEventListener("slow", e => { const d = JSON.parse(e.data); S.rec = d.recorder; S.sys = d.sys; S.mon = d.monitor; slow(); });
  es.onerror = () => { S.po = null; };
}

let inited = false;
function init(cfg) {
  S.cfg = cfg;
  if (inited) return;
  inited = true;
  $("#sysname").textContent = cfg.system.name;
  document.title = `TIMEMACHINE ${cfg.system.name}`;
  $("#b-peer").hidden = !cfg.peer.mirror;
  if (cfg.preview.enabled) {
    const u = p => `${location.protocol}//${location.hostname}:${cfg.preview.port}/${p}/whep`;
    new Preview($("#pv-in"), { url: u(cfg.preview.input), label: `INPUT · ${cfg.channels.record_input}` });
    new Preview($("#pv-pgm"), { url: u(cfg.preview.pgm), label: cfg.preview.pgm_source === "playout" ? "PLAYHEAD · playout 출력 프레임"
      : `PLAYHEAD (PGM RETURN) · ${cfg.channels.monitor_input || "—"}` });
  }
  still.mount();
  previewSplit();
  window.scenes = scenes = new Scenes({ pos: onAir, cue: () => null, go: seekTo, label }, cfg.ui.scene_seconds);
}

function applyMode(m) {
  S.mode = m;
  const air = m === "onair", cued = armed() && !air;
  document.body.classList.toggle("locked", air);
  document.body.classList.toggle("cued", cued);
  const b = $("#mode");
  b.textContent = air ? "ON AIR" : "SEARCH";
  b.className = `mode ${air ? "air" : "search"}`;
  for (const el of $$(".ctl")) el.disabled = air || cued;
  if (air || cued) { S.scrub = null; still.hide(); document.activeElement?.blur?.(); }
  $("#tl-hint").textContent = air ? "🔒 ON AIR: 타임라인 잠김" : cued ? "⏰ 예약 송출 대기: 타임라인 잠김" : "드래그 = 스크럽 · 휠 = 확대 · ↑↓ 1분 · ←→ 10초 · J/L ½초 · ,/. 1프레임 · K 재생/정지 · M 마크";
  renderMarks();
  recPanel?.modeChanged();
}

// ---- slow status (1 Hz): badges ------------------------------------------------------------------------
function badge(id, cls, text) {
  const el = $(id);
  el.className = `badge ${cls}${id === "#b-rec" ? " rec" : ""}`;
  if (text) (el.querySelector("span") || el).textContent = text;
}
function slow() {
  const r = S.rec || {};
  if (r.down) badge("#b-rec", "bad", "REC ?");
  else if (!r.wanted) badge("#b-rec", "warn", "REC OFF");
  else badge("#b-rec", r.recording ? "ok" : "bad", r.recording ? `REC ${fmtDur((r.uptime || 0) * FPS).slice(0, 8)}` : "REC ✕");
  badge("#b-sig", r.no_signal ? "bad" : r.recording ? "ok" : "", r.no_signal ? "NO SIGNAL" : "INPUT");
  recPanel.update(r);
  const d = S.sys?.disk;
  if (d?.total_gb) badge("#b-disk", d.free_gb < (d.keep_free_gb ?? 200) ? "warn" : "ok",
    d.free_gb < (d.keep_free_gb ?? 0) ? `DISK ${(d.free_gb / 1000).toFixed(2)} TB · 자동 삭제` : `DISK ${(d.free_gb / 1000).toFixed(2)} TB`);
  $("#b-peer").title = `Backup 명령 미러: ${S.cfg?.peer.url}`;
  updateMarkTimes();
  drawSys();
}

// ---- system info (bottom bar, 1 Hz; sparklines = last 60 s, history kept by the server) ----------------
const SYSH = { cpu: [], nic: new Map(), t: 0 };
function pushHist(h) {
  if (!h || h.t <= SYSH.t) return;
  SYSH.t = h.t;
  SYSH.cpu.push(h.cpu);
  if (SYSH.cpu.length > 60) SYSH.cpu.shift();
  for (const [n, v] of Object.entries(h.nics || {})) {
    const a = SYSH.nic.get(n) || [];
    a.push(v);
    if (a.length > 60) a.shift();
    SYSH.nic.set(n, a);
  }
}
api("sys/history").then(r => r.hist.forEach(pushHist)).catch(() => {});
const GB = b => `${(b / 1e9).toFixed(1)} GB`;
const bps = b => (b >= 1e9 ? `${(b / 1e9).toFixed(2)} Gb/s` : b >= 1e6 ? `${(b / 1e6).toFixed(1)} Mb/s` : `${(b / 1e3).toFixed(0)} kb/s`);
const lvl = (v, warn, bad) => (v >= bad ? "bad" : v >= warn ? "warn" : "");
const bar = (frac, cls = "") =>
  `<div class="sb-bar ${cls}"><i style="width:${Math.max(0, Math.min(100, frac * 100)).toFixed(1)}%"></i></div>`;
function spark(c, series, max, colors) {
  if (!c) return;
  const w = c.clientWidth, h = c.clientHeight, dpr = devicePixelRatio || 1;
  if (c.width !== w * dpr) { c.width = w * dpr; c.height = h * dpr; }
  const g = c.getContext("2d");
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  series.forEach((pts, i) => {
    if (pts.length < 2) return;
    g.strokeStyle = colors[i];
    g.lineWidth = 1.2;
    g.beginPath();
    pts.forEach((v, j) => {
      const x = w - (pts.length - 1 - j) * (w / 59), y = h - 1 - Math.min(1, v / max) * (h - 2);
      j ? g.lineTo(x, y) : g.moveTo(x, y);
    });
    g.stroke();
  });
}
const fmtHours = h => h >= 48 ? `${Math.floor(h)}시간 (${(h / 24).toFixed(1)}일)` : `${Math.floor(h)}시간 ${String(Math.round((h % 1) * 60)).padStart(2, "0")}분`;
// INPUT / PGM panes: the bar between them sets their width ratio (each keeps 16:9, so no black bars).
// Kept per browser; double-click the bar = half and half.
function previewSplit() {
  const bar = $("#pv-split"), a = $("#pv-in"), b = $("#pv-pgm"), box = bar.parentElement;
  const MIN = 260;   // px per pane
  const set = r => {
    a.style.flex = `${r} 1 0`;
    b.style.flex = `${1 - r} 1 0`;
  };
  const clamp = r => {
    const w = box.clientWidth - bar.offsetWidth;
    const lo = w > 2 * MIN ? MIN / w : 0.5;
    return Math.min(1 - lo, Math.max(lo, r));
  };
  let r = parseFloat(store.get("tm.pv.split", "0.5"));
  if (!(r > 0 && r < 1)) r = 0.5;
  set(r);
  bar.addEventListener("pointerdown", e => {
    if (e.button !== 0) return;
    e.preventDefault();
    bar.setPointerCapture(e.pointerId);
    bar.classList.add("drag");
    document.body.classList.add("pv-dragging");
  });
  bar.addEventListener("pointermove", e => {
    if (!bar.hasPointerCapture(e.pointerId)) return;
    const rect = box.getBoundingClientRect();
    r = clamp((e.clientX - rect.left - bar.offsetWidth / 2) / (rect.width - bar.offsetWidth));
    set(r);
  });
  const end = e => {
    if (!bar.classList.contains("drag")) return;
    bar.classList.remove("drag");
    document.body.classList.remove("pv-dragging");
    store.set("tm.pv.split", r.toFixed(3));
  };
  bar.addEventListener("pointerup", end);
  bar.addEventListener("lostpointercapture", end);
  bar.addEventListener("dblclick", () => { r = 0.5; set(r); store.set("tm.pv.split", "0.5"); });

  // right edge of the PLAYHEAD pane: sets the right column's width (--side-w). The INPUT pane keeps its
  // pixel width, so only PLAYHEAD grows or shrinks; both stay 16:9 (height follows the width).
  const rb = $("#pv-split-r"), main = box.closest("main");
  const DEF = 380, SMIN = 290, SMAX = 640;
  const setSide = w => main.style.setProperty("--side-w", `${Math.round(w)}px`);
  let side = parseFloat(store.get("tm.pv.side", String(DEF)));
  if (!(side >= SMIN && side <= SMAX)) side = DEF;
  setSide(side);
  const keepInput = (inW) => {   // after the box width changed: same INPUT width, PLAYHEAD takes the rest
    const w = box.clientWidth - bar.offsetWidth;
    if (w > 0) { r = clamp(inW / w); set(r); }
  };
  let inW0 = 0;
  rb.addEventListener("pointerdown", e => {
    if (e.button !== 0) return;
    e.preventDefault();
    rb.setPointerCapture(e.pointerId);
    rb.classList.add("drag");
    document.body.classList.add("pv-dragging");
    inW0 = a.getBoundingClientRect().width;
  });
  rb.addEventListener("pointermove", e => {
    if (!rb.hasPointerCapture(e.pointerId)) return;
    const mr = main.getBoundingClientRect(), cs = getComputedStyle(main);
    const right = mr.right - parseFloat(cs.paddingRight), gap = parseFloat(cs.columnGap) || 10;
    // the pointer = right edge of PLAYHEAD; keep both panes >= MIN px
    const maxX = right - SMIN - gap, minX = box.getBoundingClientRect().left + inW0 + bar.offsetWidth + MIN;
    const x = Math.min(maxX, Math.max(minX, e.clientX));
    side = Math.min(SMAX, Math.max(SMIN, right - x - gap));
    setSide(side);
    keepInput(inW0);
  });
  const endR = () => {
    if (!rb.classList.contains("drag")) return;
    rb.classList.remove("drag");
    document.body.classList.remove("pv-dragging");
    store.set("tm.pv.side", String(Math.round(side)));
    store.set("tm.pv.split", r.toFixed(3));
  };
  rb.addEventListener("pointerup", endR);
  rb.addEventListener("lostpointercapture", endR);
  rb.addEventListener("dblclick", () => {
    const inW = a.getBoundingClientRect().width;
    side = DEF; setSide(side); keepInput(inW);
    store.set("tm.pv.side", String(DEF)); store.set("tm.pv.split", r.toFixed(3));
  });
}
function drawSys() {
  const y = S.sys;
  if (!y) return;
  pushHist(y.hist_last);
  const cells = [];
  const cpu = y.cpu_percent ?? y.cpu ?? 0;
  cells.push(`<div class="sb" title="${esc(y.cpu_model || "")}\n${y.cpu_cores} cores / ${y.cpu_threads} threads">
    <div class="sb-h"><b>CPU</b><span class="${lvl(cpu, 65, 85)}">${cpu.toFixed(0)}%</span></div>${bar(cpu / 100, lvl(cpu, 65, 85))}
    <canvas class="sb-g" data-g="cpu"></canvas>
    <div class="sb-f">${y.cpu_threads ?? "?"} thr · load ${(y.load || []).map(v => v.toFixed(1)).join(" ")}</div></div>`);
  const mt = y.mem_total || 1, mu = y.mem_used ?? mt - (y.mem_available || 0), mp = (mu / mt) * 100;
  cells.push(`<div class="sb"><div class="sb-h"><b>RAM</b><span class="${lvl(mp, 80, 92)}">${mp.toFixed(0)}%</span></div>
    ${bar(mu / mt, lvl(mp, 80, 92))}
    <div class="sb-f">사용 ${GB(mu)} / ${GB(mt)}</div><div class="sb-f">여유 ${GB(y.mem_available || 0)}</div></div>`);
  for (const g of y.gpus || []) {
    const vr = g.mem_total_mib ? g.mem_used_mib / g.mem_total_mib : 0, u = g.util_gpu ?? 0;
    cells.push(`<div class="sb" title="${esc(g.name)}${g.power_w != null ? ` · ${g.power_w.toFixed(0)} / ${g.power_limit_w?.toFixed(0)} W` : ""}">
      <div class="sb-h"><b>GPU${y.gpus.length > 1 ? g.index : ""}</b><span class="dim ${lvl(g.temp_c ?? 0, 75, 85)}">${g.temp_c != null ? g.temp_c.toFixed(0) + "°C" : ""}</span><span class="${lvl(u, 70, 90)}">${u.toFixed(0)}%</span></div>
      ${bar(u / 100, lvl(u, 70, 90))}
      <div class="sb-f">ENC ${(g.util_enc ?? 0).toFixed(0)}% · DEC ${(g.util_dec ?? 0).toFixed(0)}%</div>
      <div class="sb-f">VRAM ${(g.mem_used_mib / 1024).toFixed(1)} / ${(g.mem_total_mib / 1024).toFixed(1)} GB</div>${bar(vr)}</div>`);
  }
  const d = y.disk || {};
  if (d.total_gb) {
    const used = 1 - d.free_gb / d.total_gb;
    cells.push(`<div class="sb wide" title="녹화 디스크 ${esc(S.cfg?.storage?.root || "")} (${esc(d.dev || "?")})">
      <div class="sb-h"><b>DISK</b><span class="dim">${esc(d.dev || "")}</span><span class="${lvl(used * 100, 85, 95)}">${(used * 100).toFixed(0)}%</span></div>
      ${bar(used, lvl(used * 100, 85, 95))}
      <div class="sb-f">여유 ${(d.free_gb / 1000).toFixed(2)} TB / ${(d.total_gb / 1000).toFixed(2)} TB</div>
      ${d.hours_left != null ? `<div class="sb-f" title="녹화 ${d.rec_gbh} GB/h ${d.rec_gbh_measured ? "(최근 1분 실측)" : "(코덱 기준 추정)"}&#10;여유 공간 전체 = ${fmtHours(d.hours_left)}&#10;여유가 ${d.keep_free_gb} GB(keep_free_gb) 아래로 내려가면 오래된 녹화부터 자동 삭제">${d.free_gb < d.keep_free_gb
        ? `<span class="warn">자동 삭제 중 · 유지 ${d.keep_free_gb} GB</span>`
        : `녹화 ≈ <b>${fmtHours(d.hours_left)}</b></div><div class="sb-f">자동삭제까지 ${fmtHours(d.hours_to_purge)}`}</div>` : ""}
      <div class="sb-f">R ${d.read_mbs ?? "-"} · W ${d.write_mbs ?? "-"} MB/s${d.busy != null ? ` · busy ${d.busy}%` : ""}</div></div>`);
  }
  const nics = (y.nics || []).filter(n => n.ips.length);
  for (const n of nics) {
    const sp = n.speed_mbps > 0 ? n.speed_mbps * 1e6 : 0, u = sp ? Math.max(n.rx_bps, n.tx_bps) / sp : 0;
    cells.push(`<div class="sb wide" title="${esc(n.name)}: ${esc(n.ips.join(", "))}${sp ? ` · link ${n.speed_mbps} Mb/s` : ""}">
      <div class="sb-h"><b>${esc(n.name)}</b><span class="dim">${esc(n.ips[0])}</span><span class="${lvl(u * 100, 60, 85)}">${sp ? (u * 100).toFixed(0) + "%" : ""}</span></div>
      ${bar(u, lvl(u * 100, 60, 85))}
      <canvas class="sb-g" data-g="nic:${esc(n.name)}"></canvas>
      <div class="sb-f"><span class="rx">▼ ${bps(n.rx_bps)}</span> <span class="tx">▲ ${bps(n.tx_bps)}</span>${sp ? ` / ${n.speed_mbps >= 1000 ? n.speed_mbps / 1000 + "G" : n.speed_mbps + "M"}` : ""}</div></div>`);
  }
  if (y.hostname && $("#hostname").textContent !== y.hostname) {
    $("#hostname").textContent = y.hostname;
    document.title = `TIMEMACHINE ${S.cfg?.system?.name || ""} · ${y.hostname}`;
  }
  $("#sysbar").innerHTML = `<div class="sb host"><b>${esc(y.hostname || "")}</b><div class="sb-f">${esc(y.time || "")}</div>
    <div class="sb-f">api ${y.api_rss_mb ?? "?"} MB</div></div>` + cells.join("");
  spark($("#sysbar [data-g=cpu]"), [SYSH.cpu], 100, ["#4fd1c5"]);
  for (const n of nics) {
    const h = SYSH.nic.get(n.name) || [], sp = n.speed_mbps > 0 ? n.speed_mbps * 1e6 : 0;
    spark($(`#sysbar [data-g="nic:${CSS.escape(n.name)}"]`), [h.map(v => v[0]), h.map(v => v[1])],
      sp || Math.max(1e6, ...h.flat()), ["#5ac8fa", "#f5a524"]);
  }
}

// ---- render loop ---------------------------------------------------------------------------------------
function render() {
  requestAnimationFrame(render);
  $("#clock").textContent = fmtClock(Date.now() / 1000).slice(0, 8);
  const st = $("#st-rate"), panel = $("#onair");
  if (!up()) {
    st.textContent = S.po?.down ? "OUTPUT 연결 없음" : "…";
    st.className = "state down";
    badge("#b-out", "bad", "OUTPUT ?");
    panel.classList.remove("playing");
  } else {
    const p = S.po;
    // "준비 중": the playout holds a command until its frames are decoded (up to 1.5 s). Its own state with
    // what comes next (PLAY / PAUSE), shown at least 0.4 s so a short one is still noticed.
    const nowMs = performance.now();
    if (p.pending) prep.until = nowMs + 400, prep.rate = p.pending_rate ?? prep.rate;
    const preparing = !S.scrub && (p.pending || nowMs < prep.until);
    const nextRate = p.pending ? (p.pending_rate ?? p.rate) : prep.rate ?? p.rate;
    if (S.scrub) { st.textContent = "⇆ SCRUB"; st.className = "state paused"; }
    else if (preparing) {
      st.innerHTML = `<span class="prep-t">준비 중</span><span class="prep-n">→ ${nextRate ? "▶ PLAY" : "❚❚ PAUSE"}</span>`;
      st.className = `state prep ${nextRate ? "to-play" : "to-pause"}`;
    } else {
      st.textContent = p.rate ? "▶ PLAY" : "❚❚ PAUSE";
      st.className = `state${p.rate ? " play" : " paused"}`;
    }
    panel.classList.toggle("playing", !!p.rate && !S.scrub && !preparing);
    panel.classList.toggle("preparing", preparing);
    $("#pv-pgm")?.classList.toggle("preparing", preparing);
    $("#btn-pp").textContent = p.rate ? "PAUSE" : "PLAY";
    const src = onAir(), live = liveIdx();
    $("#st-delay").textContent = fmtDur(live - src);
    $("#st-src").textContent = label(src);
    $("#st-live").textContent = label(live);
    $("#st-range").textContent = p.oldest ? `${label(p.oldest).slice(0, 8)} ~ (${fmtDur(live - p.oldest).slice(0, 8)})` : "기록 없음";
    const h = S.holdsHist, filler = h.length > 1 && h[h.length - 1][1] > h[0][1], under = h.length > 1 && h[h.length - 1][2] > h[0][2];
    badge("#b-out", under ? "bad" : filler ? "warn" : "ok", "OUTPUT");
    badge("#b-ref", p.ref_locked ? "ok" : "", p.ref_locked ? "REF LOCK" : "REF FREE");
    $("#st-msg").textContent = under ? "⚠ 출력 언더런 (프레임 반복)" : filler ? "필러 출력 중: 기록 없는 구간 / 디코드 대기" : p.error || "";
    $("#stats").textContent =
      `underrun ${p.underruns} · filler ${p.holds} · late ${p.late} · dropped ${p.dropped} · drift ${p.drift != null ? (p.drift >= 0 ? "+" : "") + p.drift.toFixed(1) + "f" : "?"} · repeat ${p.slips} · ` +
      `decode ${p.decode_ms}ms · seg ${p.segments} · 녹화 재시작 ${S.rec?.restarts ?? "?"} · ` +
      `PGM 프리뷰 ${S.mon?.running ? "on" : "off"} · CPU ${S.sys?.cpu ?? "?"}% · load ${S.sys?.load?.[0]?.toFixed(1) ?? "?"}`;
  }
  document.body.classList.toggle("airing", S.mode === "onair" && !!S.po?.rate);
  renderCue();
  drawTimeline();
  still.tick();
  scenes?.render();
}

// ---- timeline -----------------------------------------------------------------------------------------
const tl = $("#tl");
// the view ends at LIVE, unless the playhead is outside it (zoomed in, long delay): then it is centred on
// the playhead, in steps of half a span (no creeping redraw). Frozen while dragging so the pointer maps
// to a stable position.
let viewHold = null;
function view() {
  const span = S.span * FPS, live = liveIdx(), src = onAir();
  let right = live + 2 * FPS;
  if (S.scrub?.down && viewHold) right = viewHold;
  else if (src != null && src < right - span * 0.95) {
    const half = span / 2;   // src lands 25-75 % from the right edge
    right = Math.min(right, Math.ceil((src + span * 0.25) / half) * half);
  }
  if (!S.scrub?.down) viewHold = right;
  const left = right - span;
  return { left, right, W: tl.clientWidth, H: tl.clientHeight, x: k => ((k - left) / (right - left)) * tl.clientWidth };
}
function tickStep() { return S.span <= 300 ? 30 : S.span <= 900 ? 60 : S.span <= 3600 ? 300 : S.span <= 7200 ? 600 : 900; }

async function refreshGaps() {
  if (!up() || performance.now() - S.gapsAt < 3000) return;
  S.gapsAt = performance.now();
  const { left, right } = view();
  try {
    S.gaps = (await api(`gaps?a=${Math.floor(left)}&b=${Math.floor(Math.min(right, S.po.edge))}`)).gaps;
  } catch { /* playout down: keep the last */ }
}

function flag(g, x, y, text, color) {
  g.fillStyle = color;
  g.fillRect(x - 1, y, 2, 12);
  g.beginPath(); g.moveTo(x, y); g.lineTo(x + 9, y + 4); g.lineTo(x, y + 8); g.fill();
  g.font = "bold 10px ui-monospace, monospace"; g.textAlign = "left";
  g.fillText(text, x + 10, y + 8);
}

function drawTimeline() {
  refreshGaps();
  const v = view(), { W, H, x } = v;
  const dpr = devicePixelRatio || 1;
  if (tl.width !== W * dpr || tl.height !== H * dpr) { tl.width = W * dpr; tl.height = H * dpr; }
  const g = tl.getContext("2d");
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, W, H);
  const bandT = 18, bandB = H - 18;
  g.fillStyle = "#0e1318"; g.fillRect(0, bandT, W, bandB - bandT);
  const live = liveIdx();
  if (up()) {
    const p = S.po;
    g.fillStyle = "#1d3b2a";
    g.fillRect(x(p.oldest), bandT, x(p.edge) - x(p.oldest), bandB - bandT);
    g.fillStyle = "#6b1f1f";
    for (const [a, b] of S.gaps) if (b > p.oldest) g.fillRect(x(Math.max(a, p.oldest)), bandT, Math.max(2, x(b) - x(Math.max(a, p.oldest))), bandB - bandT);
    // recording in progress: the growing edge shimmers
    if (S.rec?.recording) {
      const ph = (performance.now() / 600) % 1;
      g.fillStyle = `rgba(255,77,77,${0.25 + 0.35 * Math.abs(Math.sin(ph * Math.PI))})`;
      g.fillRect(x(p.edge) - 14, bandT, 14, bandB - bandT);
    }
    g.fillStyle = "#3a1a1a88"; g.fillRect(x(live - minD()), bandT, x(live) - x(live - minD()), bandB - bandT);
    g.strokeStyle = "#ff4d4d88"; g.setLineDash([3, 3]);
    g.beginPath(); g.moveTo(x(live - maxD()) + .5, bandT); g.lineTo(x(live - maxD()) + .5, bandB); g.stroke(); g.setLineDash([]);
  }
  g.fillStyle = "#7d8b99"; g.font = "11px ui-monospace, monospace"; g.textAlign = "center";
  const step = tickStep(), o = off();
  const t0 = Math.ceil(timeOfIdx(v.left, o) / step) * step;
  for (let t = t0; t < timeOfIdx(v.right, o); t += step) {
    const xx = x(idxOfTime(t, o));
    g.fillRect(xx, bandB, 1, 5);
    g.fillText(fmtClock(t).slice(0, step < 60 ? 8 : 5), xx, H - 2);
  }
  // SCENE analysis: analysed range + cut lines (same pink as the strip), numbered 1-9 like the keys
  if (scenes?.data) {
    const { from, to } = scenes.data, cuts = scenes.cuts();
    if (to > v.left && from < v.right) {
      const xa = x(from), xb = x(to + 1);
      g.fillStyle = "#ff4fa322";
      g.fillRect(xa, bandT, Math.max(2, xb - xa), bandB - bandT);
      g.fillStyle = "#ff4fa3";
      cuts.forEach(k => g.fillRect(Math.round(x(k)), bandT, 1, bandB - bandT));
      g.font = "bold 10px ui-monospace, monospace";
      if (xb - xa > cuts.length * 12) {   // room for numbers
        g.textAlign = "left";
        cuts.slice(0, 9).forEach((k, i) => g.fillText(String(i + 1), x(k) + 2, bandB - 3));
      } else {   // zoomed out: one label for the group
        g.textAlign = "center";
        g.fillText(`✂${cuts.length}`, (xa + xb) / 2, bandB - 3);
      }
    }
  }
  // marks
  S.marks.forEach((m, i) => { if (m.idx > v.left && m.idx < v.right) flag(g, x(m.idx), 2, String(i + 1), "#5ac8fa"); });
  g.fillStyle = "#ff4d4d"; g.fillRect(x(live) - 1, bandT - 4, 2, bandB - bandT + 4);
  g.font = "11px ui-monospace, monospace"; g.textAlign = "right"; g.fillText("LIVE", x(live) - 4, bandB + 12);
  const src = onAir();
  if (src != null) {
    g.fillStyle = "#fff"; g.fillRect(x(src) - 1, bandT - 4, 3, bandB - bandT + 4);
    const txt = `▶ -${fmtDur(live - src).slice(0, 8)}`, tw = g.measureText(txt).width + 8;
    const lx = x(src) + 6 + tw < W ? x(src) + 6 : x(src) - 6 - tw;
    g.fillStyle = "#000a"; g.fillRect(lx, bandT + 4, tw, 15);
    g.fillStyle = "#fff"; g.textAlign = "left"; g.fillText(txt, lx + 4, bandT + 15);
  }
}

// ---- stills over the PLAYHEAD pane -------------------------------------------------------------------
const still = {
  el: null, img: null, tag: null, want: null, busy: false, hold: null, url: null, gen: 0, shownAt: 0,
  mount() {
    const v = $("#pv-pgm video");
    if (!v || this.el) return;
    const wrap = document.createElement("div");
    wrap.className = "pv-vid";
    v.replaceWith(wrap);
    wrap.append(v);
    wrap.insertAdjacentHTML("beforeend", `<div class="still" hidden><img alt=""><span></span></div>`);
    this.el = wrap.querySelector(".still");
    this.img = this.el.querySelector("img");
    this.tag = this.el.querySelector("span");
  },
  // show a still of frame k; one request in flight, always for the newest wish
  show(k, exact, settle = exact) {   // settle: keep it until the output stands on k
    if (!this.el) return;
    this.want = { k: Math.round(k), exact, settle };
    this.hold = null;
    this.pump();
  },
  async pump() {
    if (this.busy || !this.want) return;
    const w = this.want, gen = this.gen;
    this.want = null;
    this.busy = true;
    try {
      const r = await fetch(`/api/v1/frame?idx=${w.k}&exact=${w.exact ? 1 : 0}`);
      if (r.ok) {
        const blob = await r.blob();
        if (gen !== this.gen) throw 0;   // hidden meanwhile (LIVE, DELAY): never pop up again
        const url = URL.createObjectURL(blob);
        await new Promise(ok => { this.img.onload = this.img.onerror = ok; this.img.src = url; });
        if (this.url) URL.revokeObjectURL(this.url);
        this.url = url;
        this.tag.textContent = `${w.exact ? "" : "≈ "}${label(+r.headers.get("x-idx"))}`;
        this.el.hidden = false;
        this.shownAt = performance.now();
        this.el.classList.toggle("exact", w.exact);
        if (w.settle && !S.scrub?.down) this.hold = { k: +r.headers.get("x-idx") || w.k, since: null };
      } else if (w.settle) this.hide();   // not recorded / gap: show the real output
    } catch { /* api down: the real PGM stays visible */ }
    this.busy = false;
    this.pump();
  },
  // called every animation frame: drop the still once the output stands on the frame and the return
  // path had time to show it
  tick() {
    // safety: a still never covers the PGM for long (the output went elsewhere, a command failed, ...)
    if (this.el && !this.el.hidden && !S.scrub?.down && performance.now() - this.shownAt > 4000) { this.hide(); return; }
    const h = this.hold;
    if (!h || !up() || S.scrub?.down) return;
    const at = !S.po.pending && Math.abs(S.po.src - h.k) <= (S.po.rate ? 45 : 1);
    if (!at) { h.since = null; return; }
    h.since ??= performance.now();
    if (performance.now() - h.since > 650) { this.el.hidden = true; this.hold = null; }
  },
  hide() { if (this.el) this.el.hidden = true; this.hold = this.want = null; this.gen++; },
};

// scrubbing (see top): stills while dragging, one seek on release
tl.addEventListener("mousedown", e => {
  e.preventDefault();
  if (locked()) return lockedToast();
  if (!up()) return;
  S.scrub = { down: true, was: S.po.rate, target: clamp(idxAt(e)) };
  still.show(S.scrub.target, false);
});
addEventListener("mousemove", e => {
  if (!S.scrub?.down) return;
  const k = clamp(idxAt(e));
  if (k === S.scrub.target) return;
  S.scrub.target = k;
  still.show(k, false);
});
addEventListener("mouseup", e => {
  if (!S.scrub?.down) return;
  const s = S.scrub;
  s.down = false;
  s.target = clamp(idxAt(e));
  S.scrub = null;
  seekTo(s.target, s.was ? "play" : "pause");
});
function idxAt(e) { const v = view(); const r = tl.getBoundingClientRect(); return v.left + ((e.clientX - r.left) / r.width) * (v.right - v.left); }
tl.addEventListener("mousemove", e => {
  const k = idxAt(e), h = $("#tl-hover");
  h.hidden = false;
  h.style.left = `${e.offsetX}px`;
  h.textContent = `${label(k)}  delay ${fmtDur(liveIdx() - k).slice(0, 8)}`;
});
tl.addEventListener("mouseleave", () => { $("#tl-hover").hidden = true; });
tl.addEventListener("wheel", e => {   // zoom is view-only: allowed in ON AIR too
  e.preventDefault();
  const i = SPANS.findIndex(([s]) => s === S.span);
  setSpan(SPANS[Math.max(0, Math.min(SPANS.length - 1, (i < 0 ? 3 : i) + (e.deltaY > 0 ? 1 : -1)))][0]);
}, { passive: false });
function setSpan(s) {
  S.span = s;
  store.set("tm.span", s);
  S.gapsAt = 0;
  $$("#spans button").forEach(b => b.classList.toggle("on", +b.dataset.s === s));
}
$("#spans").innerHTML = SPANS.map(([s, n]) => `<button data-s="${s}">${n}</button>`).join("");
$$("#spans button").forEach(b => { b.onclick = () => setSpan(+b.dataset.s); });
setSpan(S.span);

// ---- marks --------------------------------------------------------------------------------------------
async function loadMarks() {
  try {
    S.marks = (await api("marks")).marks;
    renderMarks();
  } catch { /* api down */ }
}
const esc = s => String(s).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
function renderMarks() {
  const list = $("#mk-list");
  const focused = document.activeElement?.closest?.(".mk")?.dataset.id;
  if (focused && document.activeElement.matches("input")) return;   // never yank a field being typed in
  $("#mk-count").textContent = S.marks.length ? ` ${S.marks.length}` : "";
  if (!S.marks.length) { list.innerHTML = `<div class="dim mk-empty">마크 없음 · SEARCH 모드에서 M 또는 + MARK</div>`; return; }
  const dis = locked() ? "disabled" : "";
  // same marks in the same order: patch the rows in place. Rebuilding (innerHTML) between a button's
  // mousedown and mouseup (focusout fires right on mousedown) removes the pressed button and the click is lost.
  const rows = $$("#mk-list .mk");
  if (rows.length === S.marks.length && rows.every((r, i) => +r.dataset.id === S.marks[i].id)) {
    rows.forEach((r, i) => {
      const inp = r.querySelector(".mk-text");
      if (inp !== document.activeElement && inp.value !== S.marks[i].text) inp.value = S.marks[i].text;
      for (const el of r.querySelectorAll("input, button")) el.disabled = !!dis;
    });
    return updateMarkTimes();
  }
  list.innerHTML = S.marks.map((m, i) => `
    <div class="mk" data-id="${m.id}">
      <span class="mk-n">${i + 1}</span>
      <span class="mk-t num"></span>
      <span class="mk-d num dim"></span>
      <input class="mk-text" value="${esc(m.text)}" placeholder="메모" maxlength="200" ${dis}>
      <button class="sm" data-a="go" title="이 마크로 이동" ${dis}>▶</button>
      <button class="sm" data-a="here" title="마크 위치를 현재 PLAYHEAD 로" ${dis}>⟲</button>
      <button class="sm" data-a="cue" title="이 마크를 예약 송출 (아래 '예약' 칸의 시각)" ${dis}>⏰</button>
      <button class="sm" data-a="del" title="삭제" ${dis}>✕</button>
    </div>`).join("");
  updateMarkTimes();
}
function updateMarkTimes() {
  const live = liveIdx(), oldest = S.po?.oldest ?? 0;
  for (const row of $$("#mk-list .mk")) {
    const m = S.marks.find(x => x.id === +row.dataset.id);
    if (!m) continue;
    row.querySelector(".mk-t").textContent = label(m.idx);
    const gone = up() && m.idx < oldest;
    row.querySelector(".mk-d").textContent = gone ? "기록 삭제됨" : `-${fmtDur(live - m.idx).slice(0, 8)}`;
    row.classList.toggle("gone", gone);
  }
}
async function addMark() {
  if (locked()) return lockedToast();
  const k = onAir();
  if (k == null) return;
  try {
    const m = await api("marks", { idx: Math.round(k), text: "" });
    await loadMarks();
    // no focus on the memo field: M must keep working for the next mark. Flash the new row instead.
    const row = $(`#mk-list .mk[data-id="${m.id}"]`);
    row?.classList.add("new");
    row?.scrollIntoView({ block: "nearest" });
    setTimeout(() => row?.classList.remove("new"), 1500);
  } catch (e) { toast(e.message, "err"); }
}
async function patchMark(id, body) {
  try {
    await fetch(`/api/v1/marks/${id}`, { method: "PATCH", headers: { "content-type": "application/json" }, body: JSON.stringify(body) })
      .then(async r => { if (!r.ok) throw new Error((await r.json()).detail || r.statusText); });
  } catch (e) { toast(e.message, "err"); }
}
$("#mk-add").onclick = addMark;
$("#mk-clear").onclick = async () => {
  if (locked()) return lockedToast();
  if (!S.marks.length) return toast("마크 없음");
  if (!confirm(`마크 ${S.marks.length}개를 모두 삭제할까요?`)) return;
  try {
    const r = await fetch("/api/v1/marks", { method: "DELETE" });
    if (!r.ok) throw new Error((await r.json().catch(() => ({}))).detail || r.statusText);
    await loadMarks();
    toast("마크 모두 삭제");
  } catch (e) { toast(e.message, "err"); }
};
$("#mk-list").addEventListener("click", async e => {
  const b = e.target.closest("button[data-a]");
  if (!b) return;
  const id = +b.closest(".mk").dataset.id, m = S.marks.find(x => x.id === id);
  if (!m || locked()) return lockedToast();
  if (b.dataset.a === "go") seekTo(m.idx);
  else if (b.dataset.a === "here") { const k = onAir(); if (k != null) await patchMark(id, { idx: Math.round(k) }); }
  else if (b.dataset.a === "cue") armCue(m);
  else if (b.dataset.a === "del" && confirm(`마크 ${label(m.idx)} "${m.text}" 를 삭제할까요?`)) {
    await fetch(`/api/v1/marks/${id}`, { method: "DELETE" });
  }
});
$("#mk-list").addEventListener("change", e => {   // text: saved on Enter / leaving the field
  if (!e.target.matches(".mk-text")) return;
  patchMark(+e.target.closest(".mk").dataset.id, { text: e.target.value });
});
$("#mk-list").addEventListener("keydown", e => {
  if (e.target.matches(".mk-text") && (e.key === "Enter" || e.key === "Escape")) e.target.blur();
});
$("#mk-list").addEventListener("focusout", e => {   // leaving a memo field: show what other browsers changed meanwhile
  if (e.target.matches(".mk-text")) setTimeout(() => { if (!document.activeElement?.matches?.(".mk-text")) renderMarks(); }, 0);
});

// ---- buttons ---------------------------------------------------------------------------------------
$("#mode").onclick = () => setMode(S.mode === "onair" ? "search" : "onair");
// frame step: an absolute seek (paused) from the aimed playhead, so quick presses add up exactly (a
// relative "step" still waiting in the playout would be replaced by the next one)
function move(verb, n) {
  if (locked()) return lockedToast();
  if (!up()) return;
  if (verb !== "step") return cmd(verb, n);
  return seekTo(Math.round(onAir()) + +n, "pause");
}

// I-frame jumps (arrows, J/L, buttons): target = playhead + d seconds, snapped DOWN to its GOP's I-frame
// by the server (the key still's x-idx), the still shows at once and the output seeks to exactly that
// frame (keeps PLAY / PAUSE). Held keys: the target accumulates, one request in flight, always the newest.
const nav = { target: null, busy: false, at: 0 };
function jump(d) {
  if (locked()) return lockedToast();
  if (!up()) return;
  const base = nav.busy && nav.target != null ? nav.target : Math.round(onAir());
  nav.target = clamp(base + Math.round(d * FPS));
  aim(nav.target);   // timeline first
  navPump();
}
async function navPump() {
  if (nav.busy || nav.target == null) return;
  const want = nav.target;
  nav.busy = true;
  let k = want;
  try {
    const r = await fetch(`/api/v1/frame?idx=${want}&exact=0`);
    if (r.ok) k = +r.headers.get("x-idx") || want;   // not recorded (gap): plain seek to the target
    if (nav.target === want) { nav.target = k; aim(k); }   // the next press continues from the I-frame
    still.show(k, false, true);                       // cached on the server: instant
    await cmd("seek_idx", k);
  } catch { /* api down */ }
  nav.busy = false;
  nav.at = performance.now();
  if (nav.target !== k && nav.target !== want) navPump();   // keys pressed meanwhile
}
$$("[data-cmd]").forEach(b => { b.onclick = () => move(b.dataset.cmd, b.dataset.arg); });
$$("[data-nav]").forEach(b => { b.onclick = () => jump(+b.dataset.nav); });
for (const b of $$("button")) b.addEventListener("mousedown", e => e.preventDefault());   // keep keys on the page
$("#btn-pp").onclick = () => cmd("toggle");
function goLive() {
  if (locked()) return lockedToast();
  aim(clamp(liveIdx() - minD()));
  nav.target = null;
  still.hide();   // the jump's still waited for a frame the output no longer goes to: froze the pane
  cmd("live");
}
$("#btn-live").onclick = goLive;
$("#btn-delay").onclick = () => {
  const s = parseDelay($("#in-delay").value);
  if (s == null) return toast("delay: 숫자만 입력 (시분초프레임 → 00:30:00;00, 두 자리까지는 초)", "err");
  if (!locked()) aim(clamp(liveIdx() - s * FPS));
  nav.target = null;
  still.hide();
  cmd("delay", s.toFixed(3));
  $("#in-delay").blur();
};
$("#btn-time").onclick = () => {
  const t = parseClock($("#in-time").value);
  if (t == null) return toast("시각: 숫자만 입력 (140322 → 14:03:22, 14032215 → 14:03:22;15)", "err");
  seekTo(idxOfTime(t, off()));
  $("#in-time").blur();
};
// ---- scheduled start (cue) ------------------------------------------------------------------------------
// the time from the 예약 field; the frame = the paused PLAYHEAD, or a mark (seeked + paused by the server)
function cueTime() {
  let t = parseClock($("#in-cue").value);
  if (t == null) return null;
  while (t < serverNow() + 3) t += 86400;   // a time already past today = tomorrow
  return t;
}
async function armCue(mark) {
  if (locked()) return lockedToast();
  const at = cueTime();
  if (at == null) { $("#in-cue").focus(); return toast("예약 시각을 먼저 입력 (140000 → 14:00:00)", "err"); }
  const k = mark ? mark.idx : Math.round(onAir());
  if (!mark && S.po?.rate) return toast("PAUSE 상태에서 예약하세요: 시작할 프레임에 정지 (K / Space)", "err");
  const n = mark ? S.marks.indexOf(mark) + 1 : 0;
  const what = mark ? `마크 ${n}${mark.text ? ` "${mark.text}"` : ""} (${label(k)})` : `정지된 PLAYHEAD (${label(k)})`;
  const tomorrow = new Date(at * 1000).getDate() !== new Date(serverNow() * 1000).getDate() ? " (내일)" : "";
  if (!confirm(`${what}\n→ ${fmtClock(at)}${tomorrow} 에 재생 시작 (그 뒤 ON AIR)\n\n대기 중에는 조작이 잠깁니다. 예약할까요?`)) return;
  try {
    if (mark) { aim(k); still.show(k, true); }
    S.cue = await api("cue", mark ? { at, mark_id: mark.id } : { at });
    applyMode(S.mode);
    $("#in-cue").blur();
  } catch (e) { toast(`예약: ${e.message}`, "err"); }
}
async function cueReq(path, method) {
  try {
    const r = await fetch(`/api/v1/${path}`, { method });
    if (!r.ok) throw new Error((await r.json().catch(() => ({}))).detail || r.statusText);
  } catch (e) { toast(e.message, "err"); }
}
$("#btn-cue").onclick = () => armCue(null);
$("#cb-cancel").onclick = () => { if (confirm("예약 송출을 해제할까요? (PAUSE 상태 유지)")) cueReq("cue", "DELETE"); };
$("#cb-take").onclick = () => { if (confirm("예약 시각을 기다리지 않고 지금 재생을 시작할까요? (ON AIR)")) cueReq("cue/take", "POST"); };
function renderCue() {
  const bar = $("#cuebar"), now = serverNow(), c = S.cue;
  if (c) {
    const rem = c.at - now;
    bar.hidden = false;
    bar.className = rem <= 10 ? "soon" : "";
    $("#cb-at").textContent = fmtClock(c.at);
    $("#cb-rem").textContent = rem > 0 ? `−${fmtDur(rem * FPS)}` : "시작 중…";
    const d = up() ? c.at - timeOfIdx(c.idx, off()) : null;
    $("#cb-what").textContent = `${c.label || "PLAYHEAD"} · ${label(c.idx)} · 시작 시 지연 ${d != null ? fmtDur(d * FPS).slice(0, 8) : "?"}`;
  } else if (S.fired && now < S.fired.air) {   // committed ~0.5 s ahead in the playout: count on to the frame
    bar.hidden = false;
    bar.className = "soon";
    $("#cb-rem").textContent = `−${fmtDur((S.fired.air - now) * FPS)}`;
  } else if (S.fired && now < S.fired.until) {
    bar.hidden = false;
    bar.className = "fired";
    const err = (S.fired.air - S.fired.target) * 1000;
    $("#cb-at").textContent = fmtClock(S.fired.target);
    $("#cb-rem").textContent = "▶ 시작됨";
    $("#cb-what").textContent = `${S.fired.label || "PLAYHEAD"} · 첫 프레임 ${fmtClock(S.fired.air)} (${err >= 0 ? "+" : ""}${err.toFixed(0)} ms) · ON AIR`;
  } else bar.hidden = true;
}
maskTC($("#in-delay"));
maskTC($("#in-time"));
maskTC($("#in-cue"));
$("#in-cue").onkeydown = e => { if (e.key === "Enter") $("#btn-cue").click(); };
$("#in-delay").onkeydown = e => { if (e.key === "Enter") $("#btn-delay").click(); };
$("#in-time").onkeydown = e => { if (e.key === "Enter") $("#btn-time").click(); };
Logs.init();

// ---- keys (SEARCH only) -----------------------------------------------------------------------------
//   ↑/↓ ±1 min · ←/→ ±10 s · J/L ±0.5 s (all I-frame) · ,/. ±1 frame · K or Space play/pause
//   Home LIVE · M mark · / SCENE · 1-9 cut (Shift: frame before) · Ctrl+←/→ prev/next cut
const NAV = { ArrowUp: 60, ArrowDown: -60, ArrowRight: 10, ArrowLeft: -10, KeyL: 0.5, KeyJ: -0.5 };
addEventListener("keydown", e => {
  if ($("#sched-dlg").open) return;
  if (e.target.matches?.("input:not([type=range]):not([type=checkbox]), textarea, select")) return;
  const c = e.code, ctrl = e.ctrlKey || e.metaKey;
  const digit = !ctrl && /^(Digit|Numpad)([1-9])$/.exec(c);
  const keys = ["Space", "KeyK", "Home", "Slash", "NumpadDivide", "Comma", "Period", "KeyM", ...Object.keys(NAV)];
  if (!keys.includes(c) && !digit) return;
  if (e.altKey) return;
  e.preventDefault();
  if (locked()) return lockedToast();
  if (c === "Space" || c === "KeyK") { if (!e.repeat) cmd("toggle"); }
  else if (c === "Home") goLive();
  else if (c === "KeyM") { if (!e.repeat) addMark(); }
  else if ((c === "Slash" && !e.shiftKey) || c === "NumpadDivide") { if (!e.repeat) scenes?.run(); }
  else if (digit) { if (scenes?.data) scenes.jump(Number(digit[2]), e.shiftKey ? -1 : 0); }
  else if (ctrl && scenes?.data && (c === "ArrowLeft" || c === "ArrowRight")) scenes.step(c === "ArrowRight" ? 1 : -1);
  else if (c === "Comma") move("step", -1);
  else if (c === "Period") move("step", 1);
  else if (c in NAV) jump(NAV[c]);
});

recPanel = RecPanel({ locked: () => S.mode !== "search", lockedToast });   // recording stays usable while a cue waits
connect();
render();

// ---- foldable right-column panels (per browser) ---------------------------------------------------
for (const b of document.querySelectorAll("button.fold")) {
  const sec = b.closest("section"), key = "tm.fold." + b.dataset.fold;
  const set = (on) => {
    sec.classList.toggle("folded", on);
    b.textContent = on ? "▸" : "▾";
    b.title = on ? "펼치기" : "접기 (중요 정보만 표시)";
    try { localStorage.setItem(key, on ? "1" : ""); } catch {}
  };
  let on = false;
  try { on = localStorage.getItem(key) === "1"; } catch {}
  set(on);
  b.onmousedown = (e) => e.preventDefault();   // keep keyboard shortcuts on the page
  b.onclick = () => set(!sec.classList.contains("folded"));
}
