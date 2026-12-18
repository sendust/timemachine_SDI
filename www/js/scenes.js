// SCENE strip: scene-change score + audio peak of every frame around the cue (or the on-air frame),
// on a zoomed band (skill: playhead-scene-audio-strip, from sendust_player_allnew web/js/scenes.js).
// Frame k = timeline idx. Cut = frame whose score >= threshold = FIRST frame of the new shot.
// Clicking / cut keys set the CUE (or go on air directly in direct mode): see app.js host.go().
import { $, api, toast, store } from "./util.js";

export class Scenes {
  /* host: {pos(), cue(), go(k), label(k), busyAir()} */
  constructor(host, seconds) {
    this.h = host;
    this.data = null;
    this.busy = false;
    this.key = null;
    this.hot = null;
    this.cv = $("#sc-canvas");
    this.box = $("#sc-box");
    this.range = $("#sc-range");
    this.th = $("#sc-th");
    this.range.value = store.get("tm.scRange", seconds ?? 5);
    this.th.value = store.get("tm.scTh", 0.3);
    this.range.onchange = () => store.set("tm.scRange", this.range.value);
    this.th.oninput = () => { store.set("tm.scTh", this.th.value); this.key = null; };
    for (const [id, fn] of [["#sc-run", () => this.run()], ["#sc-close", () => this.clear()]]) {
      $(id).addEventListener("mousedown", e => e.preventDefault());   // keep keyboard focus on the page
      $(id).onclick = fn;
    }
    this.cv.addEventListener("mousedown", e => e.preventDefault());
    this.cv.addEventListener("click", e => this.click(e));
    this.cv.addEventListener("mousemove", e => this.hover(e));
    this.cv.addEventListener("mouseleave", () => { $("#sc-hover").hidden = true; this.hot = null; this.key = null; });
    new ResizeObserver(() => { this.key = null; }).observe(this.box);
  }

  sideSec() { return Math.max(1, Math.min(30, parseFloat(this.range.value) || 5)); }
  threshold() { return Math.max(0.01, Math.min(1, parseFloat(this.th.value) || 0.3)); }
  cuts() { const t = this.threshold(); return this.data ? this.data.frames.filter(([, s]) => s >= t).map(([k]) => k) : []; }

  async run() {
    this.fold(false);
    if (this.busy) return;
    let f = this.h.cue() ?? this.h.pos();
    if (f == null) return;
    f = Math.round(f);   // pos() is interpolated (fractional) while playing; the API wants a frame number
    const r = this.sideSec();
    this.busy = true;
    $("#sc-run").disabled = true;
    this.box.classList.add("busy");
    const t0 = performance.now();
    const tick = () => { $("#sc-busy-t").textContent = `SCENE 분석 중 · ±${r}s · ${((performance.now() - t0) / 1000).toFixed(0)}s`; };
    tick();
    const timer = setInterval(tick, 250);
    try {
      this.data = await api("scenes", { frame: f, before: r, after: r }, { timeout: 30000 });
      this.key = null;
    } catch (e) {
      toast(`scene: ${e.message}`, "err");
    } finally {
      clearInterval(timer);
      this.busy = false;
      this.box.classList.remove("busy");
      $("#sc-run").disabled = false;
    }
  }

  // ✕ = clear and fold the strip away; SCENE ( / ) opens it again
  clear() { this.data = null; this.key = null; $("#sc-info").textContent = ""; this.fold(true); }
  fold(on) { $("#sc-box").hidden = on; $("#sc-close").hidden = on; }

  slot() { return this.cv.clientWidth / (this.data.to - this.data.from + 1); }
  frameAt(e) {
    const r = this.cv.getBoundingClientRect();
    const k = this.data.from + Math.floor((e.clientX - r.left) / this.slot());
    return Math.max(this.data.from, Math.min(this.data.to, k));
  }
  pick(e) {   // the cut within 6 px of the pointer, else the frame itself
    const k = this.frameAt(e), px = 6 / this.slot();
    let best = null;
    for (const c of this.cuts()) if (Math.abs(c - k) <= px && (best == null || Math.abs(c - k) < Math.abs(best - k))) best = c;
    return { k: best ?? k, cut: best != null };
  }

  // every move from the strip stops on the frame (the operator is looking for an exact frame)
  click(e) { if (this.data && !this.busy) this.h.go(this.pick(e).k, "pause"); }

  step(dir) {   // Ctrl+← / Ctrl+→ from the cue (or the on-air frame)
    const cur = this.h.cue() ?? this.h.pos() ?? 0, cuts = this.cuts();
    const k = dir > 0 ? cuts.find(c => c > cur) : cuts.filter(c => c < cur).pop();
    if (k == null) return toast(dir > 0 ? "다음 컷이 없습니다" : "이전 컷이 없습니다");
    this.h.go(k, "pause");
  }

  jump(n, off = 0) {   // 1-9, Shift = the frame before the cut (last frame of the previous shot)
    const k = this.cuts()[n - 1];
    if (k == null) return toast(`컷 ${n}번이 없습니다 (컷 ${this.cuts().length}개)`);
    this.h.go(k + off, "pause");
  }

  hover(e) {
    if (!this.data) return;
    const { k, cut } = this.pick(e);
    const h = $("#sc-hover");
    const score = (this.data.frames.find(([f]) => f === k) || [, 0])[1];
    const db = this.data.peaks?.[k - this.data.from];
    h.hidden = false;
    h.style.left = `${(k - this.data.from + 0.5) * this.slot()}px`;
    h.textContent = `${this.h.label(k)}${cut ? `  ✂ 컷 (${score.toFixed(2)})` : `  ${score.toFixed(2)}`}` +
      (db != null ? `  ♪ ${db <= -90 ? "-∞" : db.toFixed(1)} dB` : "");
    if (this.hot !== (cut ? k : null)) { this.hot = cut ? k : null; this.key = null; }
  }

  // every animation frame; the canvas is redrawn only when something changed
  render() {
    $("#sc-th-v").textContent = this.threshold().toFixed(2);
    const d = this.data;
    $("#sc-empty").hidden = !!d;
    const head = $("#sc-head"), cueEl = $("#sc-cue");
    if (!d) { head.hidden = cueEl.hidden = true; this._draw(null); return; }
    const slot = this.slot();
    const pos = this.h.pos(), cue = this.h.cue();
    const place = (el, k) => {
      el.hidden = k == null || k < d.from || k > d.to;
      if (!el.hidden) el.style.left = `${(k - d.from + 0.5) * slot}px`;
    };
    place(head, pos);
    place(cueEl, cue);
    const cuts = this.cuts();
    const on = cue == null ? -1 : cuts.indexOf(cue);
    if (!this.busy) $("#sc-info").textContent =
      `${this.h.label(d.from)} – ${this.h.label(d.to)} · 컷 ${cuts.length}개 · ${d.elapsed}s` + (on >= 0 ? ` · CUE = 컷 ${on + 1}` : "");
    this._draw(cuts);
  }

  _draw(cuts) {
    const d = this.data;
    const W = this.cv.clientWidth, H = this.cv.clientHeight;
    const key = `${W}|${H}|${this.threshold()}|${d?.from}|${d?.to}|${this.hot}`;
    if (key === this.key) return;
    this.key = key;
    const dpr = devicePixelRatio || 1;
    this.cv.width = W * dpr; this.cv.height = H * dpr;
    const g = this.cv.getContext("2d");
    g.scale(dpr, dpr);
    g.clearRect(0, 0, W, H);
    if (!d) return;
    const slot = this.slot();
    const th = this.threshold(), base = H - 14;
    const aH = Math.max(20, Math.round(H * 0.3)), sBase = base - aH - 4;
    const y = v => sBase - Math.sqrt(Math.min(1, v)) * (sBase - 4);
    const ay = db => base - Math.max(0, Math.min(1, (db + 60) / 60)) * aH;
    const w = Math.max(1, slot - 1);
    // second ticks (clock time)
    g.fillStyle = "#6b7c8f";
    g.font = "10px ui-monospace, monospace";
    g.textAlign = "left";
    let lastSec = null, lastX = -1e9;
    const labelW = g.measureText("00:00").width + 8;   // wide ranges: label only every n-th second
    for (let k = d.from; k <= d.to; k++) {
      const s = this.h.label(k).slice(0, 8);
      if (s === lastSec) continue;
      const first = lastSec === null;
      lastSec = s;
      if (first) continue;
      const x = (k - d.from) * slot;
      g.fillRect(x, base, 1, 4);
      if (x - lastX >= labelW) { g.fillText(s.slice(3), x + 2, H - 2); lastX = x; }
    }
    g.fillStyle = "#26303c"; g.fillRect(0, sBase + 2, W, 1);
    g.fillStyle = "#1c2530";
    for (const db of [-20, -6]) g.fillRect(0, Math.round(ay(db)), W, 1);
    g.fillStyle = "#4fd1c5";
    for (const [k, s] of d.frames) g.fillRect((k - d.from) * slot, y(s), w, Math.max(1, sBase - y(s)));
    g.strokeStyle = "#e8b931"; g.setLineDash([4, 3]);
    g.beginPath(); g.moveTo(0, Math.round(y(th)) + 0.5); g.lineTo(W, Math.round(y(th)) + 0.5); g.stroke();
    g.setLineDash([]);
    (d.peaks || []).forEach((db, i) => {
      if (db == null || db <= -60) return;
      g.fillStyle = db > -6 ? "#f0524f" : db > -20 ? "#e8c547" : "#4cc26e";
      g.fillRect(i * slot, ay(db), w, base - ay(db));
    });
    g.fillStyle = "#6b7c8f"; g.textBaseline = "top";
    g.fillText("AUDIO 1+2", 3, sBase + 4);
    g.fillText("SCENE", 3, 2);
    for (const k of cuts) {
      g.fillStyle = k === this.hot ? "#ffc2e2" : "#ff4fa3";
      g.fillRect((k - d.from) * slot, 0, Math.max(2, slot - 1), base);
    }
    g.font = "bold 12px ui-monospace, monospace";
    cuts.slice(0, 9).forEach((k, i) => {
      g.fillStyle = k === this.hot ? "#ffc2e2" : "#ff4fa3";
      g.fillText(String(i + 1), (k - d.from) * slot + Math.max(2, slot - 1) + 2, 2);
    });
  }
}
