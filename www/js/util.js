// Shared helpers: REST, toast, frame <-> clock time formatting.
export const $ = (s, el = document) => el.querySelector(s);
export const $$ = (s, el = document) => [...el.querySelectorAll(s)];
export const FPS = 30000 / 1001;

export async function api(path, body, { timeout = 8000 } = {}) {
  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), timeout);
  const opt = { signal: ac.signal };
  if (body !== undefined) Object.assign(opt, { method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify(body) });
  let r;
  try {
    r = await fetch(`/api/v1/${path}`, opt);
  } catch (e) {
    throw new Error(e.name === "AbortError" ? `응답 없음 (${timeout / 1000}s)` : e.message);
  } finally {
    clearTimeout(timer);
  }
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(typeof j.detail === "string" ? j.detail : r.statusText);
  return j;
}

let toastT = null;
export function toast(msg, kind = "") {
  const el = $("#toast");
  el.textContent = msg;
  el.className = `show ${kind}`;
  clearTimeout(toastT);
  toastT = setTimeout(() => { el.className = ""; }, 2500);
}

export const store = {
  get(k, d) { try { return localStorage.getItem(k) ?? d; } catch { return d; } },
  set(k, v) { try { localStorage.setItem(k, v); } catch { /* private mode */ } },
};

const p2 = n => String(n).padStart(2, "0");

// unix time of timeline frame k (liveOffset = input clock drift in frames, from the playout status)
export const timeOfIdx = (k, off = 0) => (k - off) / FPS;
export const idxOfTime = (t, off = 0) => Math.round(t * FPS + off);

// "HH:MM:SS.ff" local clock time; ff = frame within the second
export function fmtClock(t) {
  if (!isFinite(t)) return "--:--:--.--";
  const d = new Date(Math.floor(t) * 1000);
  const ff = Math.min(29, Math.floor((t - Math.floor(t)) * FPS));
  return `${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}.${p2(ff)}`;
}

// duration in frames -> "HH:MM:SS.ff" (ff in 29.97 frames)
export function fmtDur(frames) {
  if (!isFinite(frames)) return "--:--:--.--";
  const neg = frames < 0;
  let f = Math.abs(Math.round(frames));
  const sec = Math.floor(f / FPS);
  const ff = Math.min(29, Math.round(f - sec * FPS));
  return `${neg ? "-" : ""}${p2(Math.floor(sec / 3600))}:${p2(Math.floor(sec / 60) % 60)}:${p2(sec % 60)}.${p2(ff)}`;
}

// "1:02:03.15" | "62:03" | "75" | "75.5" -> seconds
export function parseDur(s) {
  s = String(s).trim();
  if (!s) return null;
  const m = /^(?:(\d+):)?(?:(\d+):)?(\d+(?:\.\d+)?)$/.exec(s.replace(/,/g, "."));
  if (!m) return null;
  const parts = s.split(":");
  let sec = 0;
  for (const p of parts) sec = sec * 60 + parseFloat(p);
  // a ".ff" after whole seconds in h:m:s form means frames, not decimals
  const ff = /:(\d+)\.(\d{1,2})$/.exec(s);
  if (ff) sec = sec - parseFloat(`0.${ff[2]}`) + parseInt(ff[2], 10) / FPS;
  return isFinite(sec) ? sec : null;
}

// "HH:MM:SS[.ff]" today (or yesterday if that is in the future) -> unix time
export function parseClock(s) {
  const m = /^(\d{1,2}):(\d{2})(?::(\d{2}))?(?:[.:;](\d{1,2}))?$/.exec(String(s).trim());
  if (!m) return null;
  const d = new Date();
  d.setHours(+m[1], +m[2], +(m[3] || 0), 0);
  let t = d.getTime() / 1000 + (m[4] ? +m[4] / FPS : 0);
  if (t > Date.now() / 1000 + 1) t -= 86400;
  return t;
}
