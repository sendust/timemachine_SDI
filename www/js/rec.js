// REC panel (start / stop / remaining time / +10 min / open end) and the schedule dialog.
// The recorder service owns the timer and the schedules (they run without any page open); this only
// shows its status (1 Hz "slow" event) and sends commands.
// ON AIR: START, +10 min and OPEN END stay usable (they only keep the recording going); STOP and
// schedule editing are locked like every other control.
import { $, api, toast } from "./util.js";

const p2 = n => String(n).padStart(2, "0");
const hms = s => { s = Math.max(0, Math.floor(s)); return `${p2(Math.floor(s / 3600))}:${p2(Math.floor(s / 60) % 60)}:${p2(s % 60)}`; };
const hm = t => { const d = new Date(t * 1000); return `${p2(d.getHours())}:${p2(d.getMinutes())}`; };
const DAYS = "월화수목금토일";
const dayLabel = t => { const d = new Date(t * 1000); return `${p2(d.getMonth() + 1)}-${p2(d.getDate())}(${DAYS[(d.getDay() + 6) % 7]})`; };
const durLabel = m => m % 60 ? (m >= 60 ? `${Math.floor(m / 60)}h${m % 60}m` : `${m}분`) : `${m / 60}h`;
const SOON = 300;   // last 5 minutes: the panel blinks

export function RecPanel({ locked, lockedToast }) {
  let r = {}, at = 0;
  const send = async (cmd, body = {}, okMsg) => {
    try { await api(`recorder/${cmd}`, body); if (okMsg) toast(okMsg); } catch (e) { toast(e.message, "err"); }
  };

  $("#rp-start").onclick = () => send("start", {}, `녹화 시작 (${durLabel(r.default_minutes || 120)})`);
  $("#rp-startopen").onclick = () => send("start", { open_end: true }, "녹화 시작 (OPEN END)");
  $("#rp-ext").onclick = () => send("extend", {}, `+${r.extend_minutes || 10}분 연장`);
  $("#rp-open").onclick = () => send("openend", {}, "OPEN END: 정지할 때까지 녹화");
  $("#rp-stop").onclick = () => {
    if (locked()) return lockedToast();
    const sch = r.by && r.by !== "manual" ? `\n예약 녹화 "${r.by_name}" 이번 회차를 중단합니다 (다음 회차는 그대로).` : "";
    if (!confirm(`녹화를 정지할까요?${sch}\n정지한 동안의 구간은 송출할 수 없습니다.`)) return;
    send("stop", {}, "녹화 정지");
  };
  $("#rp-sched").onclick = () => dlg.open();

  function update(rec) { r = rec || {}; at = performance.now(); tick(); }

  // 4 Hz: remaining time counts down between the 1 Hz status updates
  function tick() {
    const box = $("#recp"), on = !!r.wanted && !r.down;
    const rem = r.remaining != null ? r.remaining - (performance.now() - at) / 1000 : null;
    box.classList.toggle("on", on && !!r.recording);
    box.classList.toggle("fail", on && !r.recording);
    box.classList.toggle("soon", on && rem != null && rem < SOON);
    $("#rp-state").textContent = r.down ? "RECORDER ?" : !r.wanted ? "STOPPED" : r.recording ? "● RECORDING" : "STARTING / ✕";
    $("#rp-by").textContent = on && r.by && r.by !== "manual" ? `예약: ${r.by_name}` : "";
    $("#rp-rem").textContent = !on ? "--:--:--" : rem == null ? "OPEN END" : hms(rem);
    $("#rp-end").textContent = !on ? "" : r.until ? `남음 · ${hm(r.until)} 종료` : "정지할 때까지";
    $("#rp-start").textContent = `● START ${durLabel(r.default_minutes || 120)}`;
    $("#rp-ext").textContent = `+${r.extend_minutes || 10}분`;
    for (const id of ["#rp-start", "#rp-startopen"]) $(id).hidden = on;
    for (const id of ["#rp-ext", "#rp-stop"]) $(id).hidden = !on;
    $("#rp-ext").disabled = on && r.until == null;
    $("#rp-open").hidden = !on || r.until == null;
    $("#rp-stop").disabled = locked();
    const n = r.next;
    $("#rp-next").textContent = n ? `다음 예약: ${dayLabel(n.start)} ${hm(n.start)}–${hm(n.end)} ${n.name}` : "예약 없음";
  }
  setInterval(tick, 250);

  const dlg = SchedDialog({ locked, rec: () => r });
  return { update, modeChanged: () => { tick(); dlg.modeChanged(); } };
}

// ---- schedule dialog ---------------------------------------------------------------------------------
function SchedDialog({ locked, rec }) {
  const el = $("#sched-dlg");
  let items = [], upcoming = [], dirty = false;

  const ro = () => locked();
  const setDirty = d => { dirty = d; $("#sd-dirty").textContent = d ? "저장하지 않은 변경" : ""; };

  async function open() {
    try { ({ items, upcoming } = await api("schedules")); } catch (e) { return toast(e.message, "err"); }
    setDirty(false);
    render();
    el.showModal();
  }

  function render() {
    el.classList.toggle("ro", ro());
    const dis = ro() ? "disabled" : "";
    $("#sd-list").innerHTML = items.length ? "" : `<div class="dim" style="padding:8px 0">예약 없음</div>`;
    items.forEach((s, i) => {
      const row = document.createElement("div");
      row.className = `sd${s.enabled ? "" : " off"}`;
      const all = s.days.length === 7;
      row.innerHTML = `
        <input type="checkbox" data-f="enabled" ${s.enabled ? "checked" : ""} ${dis} title="사용">
        <input type="text" data-f="name" placeholder="이름 (예: 9시 뉴스)" maxlength="60" ${dis}>
        <div class="sd-days"><button class="all${all ? " on" : ""}" data-all ${dis}>매일</button>${
          [...DAYS].map((d, k) => `<button class="${s.days.includes(k) ? "on" : ""}" data-day="${k}" ${dis}>${d}</button>`).join("")}</div>
        <input type="text" class="num" data-f="start" value="${s.start}" maxlength="5" placeholder="HH:MM" ${dis} title="시작 시각 (24시간, 예: 21:00)">
        <span class="mins"><input type="number" data-f="minutes" min="1" max="1440" value="${s.minutes}" ${dis}>분</span>
        <button data-del ${dis} title="삭제">✕</button>`;
      row.querySelector("[data-f=name]").value = s.name;
      row.onchange = e => {
        const f = e.target.dataset.f;
        if (f === "enabled") s.enabled = e.target.checked;
        else if (f === "minutes") s.minutes = Math.max(1, Math.min(1440, Math.round(+e.target.value || 0)));
        else if (f === "start") {
          const m = /^(\d{1,2}):?(\d{2})$/.exec(e.target.value.trim());
          if (m && +m[1] < 24 && +m[2] < 60) s.start = `${p2(+m[1])}:${m[2]}`;
          else toast("시작 시각: HH:MM (24시간)", "err");
          e.target.value = s.start;
        }
        else if (f) s[f] = e.target.value;
        setDirty(true);
        if (f === "enabled") render();
      };
      row.onclick = e => {
        const b = e.target.closest("button");
        if (!b || b.disabled) return;
        if (b.dataset.day != null) {
          const k = +b.dataset.day;
          s.days = s.days.includes(k) ? s.days.filter(x => x !== k) : [...s.days, k].sort();
        } else if (b.dataset.all != null) s.days = s.days.length === 7 ? [] : [0, 1, 2, 3, 4, 5, 6];
        else if (b.dataset.del != null) {
          if (!confirm(`예약 "${s.name || s.start}" 을 삭제할까요?`)) return;
          items.splice(i, 1);
        } else return;
        setDirty(true);
        render();
      };
      $("#sd-list").append(row);
    });
    renderUpcoming();
    $("#sd-add").disabled = $("#sd-save").disabled = ro();
  }

  function renderUpcoming() {
    const now = Date.now() / 1000, r = rec();
    $("#sd-up").innerHTML = upcoming.length ? "" : `<div class="dim">없음</div>`;
    for (const o of upcoming) {
      const running = o.start <= now && r.wanted && r.by === o.id;
      const st = o.skipped ? "건너뜀" : running ? "● 녹화 중" : o.start <= now ? (o.handled ? "중단됨" : "곧 시작")
        : o.handled ? "처리됨" : "예정";
      const row = document.createElement("div");
      row.className = `su${o.skipped ? " skipped" : ""}`;
      const canSkip = o.start > now && !o.handled;
      row.innerHTML = `<span class="num">${dayLabel(o.start)} ${hm(o.start)}–${hm(o.end)}</span><span></span>
        <span class="su-s${running ? " run" : ""}">${st}</span>
        ${canSkip ? `<button ${ro() ? "disabled" : ""}>${o.skipped ? "복원" : "건너뛰기"}</button>` : "<span></span>"}`;
      row.children[1].textContent = o.name || "(이름 없음)";
      const b = row.querySelector("button");
      if (b) b.onclick = async () => {
        if (dirty) return toast("먼저 저장하세요", "err");
        try { ({ items, upcoming } = await api("schedules/skip", { id: o.id, start: Math.round(o.start), skip: !o.skipped })); render(); }
        catch (e) { toast(e.message, "err"); }
      };
      $("#sd-up").append(row);
    }
  }

  $("#sd-add").onclick = () => {
    items.push({ id: "", name: "", enabled: true, days: [0, 1, 2, 3, 4, 5, 6], start: "09:00", minutes: 120, skip: [] });
    setDirty(true);
    render();
    $("#sd-list").lastElementChild?.querySelector("[data-f=name]")?.focus();
  };
  $("#sd-save").onclick = async () => {
    const bad = items.find(s => !s.days.length || !/^\d\d:\d\d$/.test(s.start));
    if (bad) return toast(`"${bad.name || bad.start}": 요일과 시작 시각을 확인하세요`, "err");
    try {
      const res = await fetch("/api/v1/schedules", { method: "PUT", headers: { "content-type": "application/json" }, body: JSON.stringify({ items }) });
      const j = await res.json().catch(() => ({}));
      if (!res.ok) throw new Error(typeof j.detail === "string" ? j.detail : res.statusText);
      ({ items, upcoming } = j);
      setDirty(false);
      render();
      toast("예약 저장");
    } catch (e) { toast(e.message, "err"); }
  };
  el.addEventListener("cancel", e => { if (dirty && !confirm("저장하지 않은 변경이 있습니다. 닫을까요?")) e.preventDefault(); });
  el.addEventListener("close", () => setDirty(false));
  $("#sd-cancel").onclick = () => { if (!dirty || confirm("저장하지 않은 변경이 있습니다. 닫을까요?")) el.close(); };

  return { open, modeChanged: () => { if (el.open) render(); } };
}
