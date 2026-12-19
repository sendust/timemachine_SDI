// Log panel: lines of tm-api / tm-playout / tm-recorder (logs/*.log) with filters, and a summary of
// what tm-playout did in the last 1-3 hours. Display only (works in ON AIR mode too).
import { $, $$, api, toast, store } from "./util.js";

const p2 = n => String(n).padStart(2, "0");
const hms = t => { const d = new Date(t * 1000); return `${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}`; };
const mdhms = t => { const d = new Date(t * 1000); return `${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${hms(t)}`; };
const esc = s => String(s).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
const fmtSec = s => s >= 3600 ? `${Math.floor(s / 3600)}h ${p2(Math.floor(s / 60) % 60)}m` : s >= 60 ? `${Math.floor(s / 60)}m ${p2(Math.round(s) % 60)}s` : `${Math.round(s)}s`;

export const Logs = {
  timer: null,
  busy: false,
  sumHours: 0,

  init() {
    const panel = $("#logp");
    for (const cb of $$("#logp [data-src]")) cb.checked = store.get(`log.src.${cb.dataset.src}`, "1") === "1";
    $("#log-level").value = store.get("log.level", "INFO");
    $("#log-status").checked = store.get("log.status", "0") === "1";
    $("#log-q").value = store.get("log.q", "");
    $("#log-n").value = store.get("log.n", "500");
    const save = () => {
      for (const cb of $$("#logp [data-src]")) store.set(`log.src.${cb.dataset.src}`, cb.checked ? "1" : "0");
      store.set("log.level", $("#log-level").value);
      store.set("log.status", $("#log-status").checked ? "1" : "0");
      store.set("log.q", $("#log-q").value);
      store.set("log.n", $("#log-n").value);
      this.load(true);
    };
    for (const el of $$("#logp .log-bar input:not(#log-q):not(#log-follow), #logp .log-bar select")) el.onchange = save;
    let qT = 0;
    $("#log-q").oninput = () => { clearTimeout(qT); qT = setTimeout(save, 300); };
    $("#log-q").onkeydown = e => { if (e.key === "Escape") { e.target.value = ""; save(); } e.stopPropagation(); };
    $("#log-follow").onchange = () => this.schedule();
    for (const b of $$("#logp [data-sum]")) b.onclick = () => this.summary(Number(b.dataset.sum));

    $("#btn-log").onclick = () => {
      panel.hidden = !panel.hidden;
      $("#btn-log").classList.toggle("on", !panel.hidden);
      if (!panel.hidden) this.load(true);
      this.schedule();
    };
  },

  schedule() {
    clearInterval(this.timer);
    if (!$("#logp").hidden && $("#log-follow").checked) this.timer = setInterval(() => this.load(false), 2000);
  },

  async load(jump) {
    if (this.busy) return;
    this.busy = true;
    try {
      const src = $$("#logp [data-src]").filter(c => c.checked).map(c => c.dataset.src).join(",");
      const el = $("#log");
      if (!src) { el.innerHTML = `<div class="empty">소스를 하나 이상 선택하세요</div>`; return; }
      const qs = new URLSearchParams({ src, n: $("#log-n").value, level: $("#log-level").value,
                                       q: $("#log-q").value.trim(), status: $("#log-status").checked ? "1" : "0" });
      const { lines } = await api(`logs?${qs}`);
      const atEnd = el.scrollHeight - el.scrollTop - el.clientHeight < 30;
      const today = new Date().toDateString();
      el.innerHTML = lines.length ? lines.map(l => {
        const t = new Date(l.t * 1000).toDateString() === today ? hms(l.t) : mdhms(l.t);
        return `<div class="ln l-${esc(l.lvl)}"><span class="t">${t}</span> <span class="s s-${esc(l.src)}">${esc(l.src)}</span>` +
               `<span class="m">${l.lvl === "INFO" || l.lvl === "STATUS" ? "" : esc(l.lvl[0]) + " "}${esc(l.msg)}</span></div>`;
      }).join("") : `<div class="empty">조건에 맞는 줄이 없습니다</div>`;
      if (jump || atEnd) el.scrollTop = el.scrollHeight;   // reading older lines: stay where the user is
    } catch (e) {
      if (jump) toast(`로그: ${e.message}`, "err");
    } finally {
      this.busy = false;
    }
  },

  async summary(hours) {
    const box = $("#log-sum");
    if (this.sumHours === hours && !box.hidden) {   // same button again: close
      box.hidden = true;
      this.sumHours = 0;
      for (const b of $$("#logp [data-sum]")) b.classList.remove("on");
      return;
    }
    this.sumHours = hours;
    for (const b of $$("#logp [data-sum]")) b.classList.toggle("on", Number(b.dataset.sum) === hours);
    box.hidden = false;
    box.innerHTML = `<span class="dim">playout 최근 ${hours}시간 분석 중…</span>`;
    let s;
    try {
      s = await api(`logs/summary?hours=${hours}`, undefined, { timeout: 20000 });
    } catch (e) {
      box.innerHTML = `<span class="bad">요약 실패: ${esc(e.message)}</span>`;
      return;
    }
    const V = { ok: "정상", warn: "주의", bad: "문제" }[s.verdict];
    const r = (x, d = 3, u = "") => x ? `${x.min.toFixed(d)} ~ ${x.max.toFixed(d)}${u} (now ${x.last.toFixed(d)}${u})` : "-";
    const c = s.counters;
    const kv = (k, v, cls = "") => `<div><span>${k}</span> <b class="${cls}">${v}</b></div>`;
    const n0 = v => v ? "bad" : "";
    const cmds = Object.entries(s.commands).map(([k, v]) => `${esc(k)} ${v}`).join(" · ") || "없음";
    const ev = s.notable.map(e => {
      const span = e.count > 1 ? ` <span class="n">×${e.count} (~${hms(e.last)})</span>` : "";
      const msg = e.count > 1 && e.last_msg !== e.msg ? `${e.msg}  →  ${e.last_msg}` : e.msg;
      return `<div class="l-${esc(e.lvl)}">${mdhms(e.t)}${span} ${esc(msg)}</div>`;
    }).join("");
    box.innerHTML = `
      <div class="sum-h"><b>tm-playout 최근 ${hours}시간</b> <span class="v ${s.verdict}">${V}</span>
        <span class="dim">${mdhms(s.since)} ~ ${hms(s.now)} · 상태 ${s.samples}개 (${fmtSec(s.covered_sec)})</span></div>
      ${s.problems.length ? `<div class="bad">문제: ${s.problems.map(esc).join(" · ")}</div>` : ""}
      ${s.warnings.length ? `<div class="warn">주의: ${s.warnings.map(esc).join(" · ")}</div>` : ""}
      <div class="sum-g">
        ${kv("underrun", c.underruns, n0(c.underruns))}${kv("late", c.late, n0(c.late))}${kv("dropped", c.dropped, n0(c.dropped))}
        ${kv("filler(hold)", c.holds, c.holds ? "warn" : "")}${kv("repeat/slip", c.slips, c.slips ? "warn" : "")}
        ${kv("tail drop", c.mismatches)}${kv("(re)start", s.restarts, s.restarts ? "warn" : "")}
        ${kv("상태 공백 >15s", s.gaps.length, s.gaps.length ? "warn" : "")}${kv("pause 비율", s.paused_pct + "%")}
        ${kv("REF", s.ref_locked ? "LOCK" : "FREE")}
      </div>
      <div class="sum-x">
        <div><span class="dim">delay</span> ${r(s.delay, 3, " s")}</div>
        <div><span class="dim">drift</span> ${r(s.drift, 2, " f")}</div>
        <div><span class="dim">buffered / queue 최소</span> ${s.buffered ? s.buffered.min : "-"} / ${s.queue ? s.queue.min : "-"}
             · <span class="dim">decode 최대</span> ${s.decode_ms ? s.decode_ms.max.toFixed(1) : "-"} ms
             · <span class="dim">seek 최대</span> ${s.seek_first_ms ? s.seek_first_ms.max.toFixed(1) : "-"} ms</div>
        <div><span class="dim">명령</span> ${cmds}</div>
      </div>
      <div class="dim" style="margin-top:6px">주요 이벤트 ${s.notable_total ? `(${s.notable.length}${s.notable_total > s.notable.length ? ` / ${s.notable_total}` : ""})` : "없음"}</div>
      ${ev ? `<div class="sum-ev">${ev}</div>` : ""}`;
    const evb = box.querySelector(".sum-ev");
    if (evb) evb.scrollTop = evb.scrollHeight;
  },
};
