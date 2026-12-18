// WHEP (MediaMTX WebRTC) preview with a stereo dBFS meter.
// The audio track is routed through a zero-gain node to the destination: some browsers stall an RTP
// audio decoder whose track is not connected to a live graph. Chrome also delivers silence to WebAudio
// for a remote track that only plays in a MUTED element (the meter of a muted pane stayed dead while an
// un-muted one worked): every track also plays in its own hidden <audio> at volume 0.
// "🔈" unmutes the <video> element.
const METER_MIN = -60, METER_MAX = 0;

// The AudioContext is created only after the first click / key on the page: created earlier, Chrome
// leaves it suspended and logs "The AudioContext was not allowed to start" (meters show CLICK meanwhile).
let actx = null;
const waiting = new Set();   // previews whose meter waits for that first gesture
function audioCtx() {
  if (!actx) {
    if (!navigator.userActivation?.hasBeenActive) return null;
    actx = new AudioContext();
  }
  if (actx.state === "suspended") actx.resume().catch(() => {});
  return actx;
}
// browsers start AudioContext (and un-muted media) only after a user gesture: retry on any click / key
const kick = () => {
  if (audioCtx()) for (const p of waiting) { waiting.delete(p); p.attachMeter(p.pendingMs); }
  for (const a of document.querySelectorAll("audio.pv-tap")) if (a.paused) a.play().catch(() => {});
};
addEventListener("pointerdown", kick, { capture: true });
addEventListener("keydown", kick, { capture: true });

export class Preview {
  constructor(box, { url, label }) {
    this.box = box;
    this.url = url;
    box.innerHTML = `
      <div class="pv-head"><span class="pv-label">${label}</span><span class="pv-state">…</span>
        <button class="pv-mute" title="소리 듣기 / 끄기">🔇</button></div>
      <div class="pv-body"><video muted playsinline autoplay></video>
        <div class="meter"><div class="m-ch"><i></i><b></b></div><div class="m-ch"><i></i><b></b></div>
          <div class="m-hint" title="브라우저가 오디오를 막고 있음: 페이지를 한 번 클릭">CLICK</div><div class="m-scale">${[0, -6, -12, -18, -30, -45, -60].map(d => `<span style="top:${((METER_MAX - d) / (METER_MAX - METER_MIN)) * 100}%">${d}</span>`).join("")}</div></div>
      </div>`;
    this.video = box.querySelector("video");
    this.meterEl = box.querySelector(".meter");
    this.tap = document.createElement("audio");
    this.tap.className = "pv-tap";
    this.tap.autoplay = true;
    this.tap.volume = 0;
    this.tap.hidden = true;
    box.append(this.tap);
    this.stateEl = box.querySelector(".pv-state");
    this.masks = [...box.querySelectorAll(".m-ch i")];
    this.peaks = [...box.querySelectorAll(".m-ch b")];
    this.lv = [METER_MIN, METER_MIN];
    this.pk = [{ v: METER_MIN, t: 0 }, { v: METER_MIN, t: 0 }];
    box.querySelector(".pv-mute").onclick = e => {
      this.video.muted = !this.video.muted;
      e.target.textContent = this.video.muted ? "🔇" : "🔈";
      audioCtx();
    };
    this.fails = 0;
    this.connect();
    this.draw();
  }

  state(s) { this.stateEl.textContent = s; this.box.dataset.state = s; }

  async connect() {
    clearTimeout(this.retryT);
    this.pc?.close();
    const pc = this.pc = new RTCPeerConnection();
    pc.addTransceiver("video", { direction: "recvonly" });
    pc.addTransceiver("audio", { direction: "recvonly" });
    const stream = new MediaStream();
    pc.ontrack = e => {
      stream.addTrack(e.track);
      this.video.srcObject = stream;
      if (e.track.kind === "audio") {
        const ms = new MediaStream([e.track]);
        this.tap.srcObject = ms;
        this.tap.play().catch(() => {});   // before a user gesture: kick() retries
        this.attachMeter(ms);
      }
    };
    pc.onconnectionstatechange = () => {
      if (pc !== this.pc) return;
      this.state(pc.connectionState);
      if (pc.connectionState === "connected") this.fails = 0;
      if (["failed", "disconnected", "closed"].includes(pc.connectionState)) this.retry();
    };
    try {
      const offer = await pc.createOffer();
      await pc.setLocalDescription(offer);
      const r = await fetch(this.url, { method: "POST", headers: { "content-type": "application/sdp" }, body: offer.sdp });
      if (!r.ok) throw new Error(r.status === 404 ? "신호 없음" : `HTTP ${r.status}`);
      await pc.setRemoteDescription({ type: "answer", sdp: await r.text() });
    } catch (e) {
      this.state(`off (${e.message})`);
      this.retry();
    }
  }

  retry() {
    clearTimeout(this.retryT);
    this.fails++;
    this.retryT = setTimeout(() => this.connect(), Math.min(10000, 1000 * this.fails));
  }

  attachMeter(ms) {
    const ctx = audioCtx();
    if (!ctx) { this.pendingMs = ms; waiting.add(this); return; }
    this.src?.disconnect();   // reconnect: drop the previous graph
    const src = this.src = ctx.createMediaStreamSource(ms);
    const mute = ctx.createGain();
    mute.gain.value = 0;
    src.connect(mute).connect(ctx.destination);
    const split = ctx.createChannelSplitter(2);
    src.connect(split);
    this.an = [0, 1].map(i => {
      const a = ctx.createAnalyser();
      a.fftSize = 1024;
      split.connect(a, i);
      return a;
    });
    this.buf = new Float32Array(1024);
  }

  draw() {
    requestAnimationFrame(() => this.draw());
    this.meterEl.classList.toggle("suspended", !actx || actx.state !== "running");
    if (!this.an) return;
    const now = performance.now();
    this.an.forEach((a, i) => {
      a.getFloatTimeDomainData(this.buf);
      let s = 0;
      for (const v of this.buf) s += v * v;
      const rms = Math.sqrt(s / this.buf.length);
      const db = rms > 0 ? Math.max(METER_MIN, 20 * Math.log10(rms)) : METER_MIN;
      this.lv[i] += (db - this.lv[i]) * (db > this.lv[i] ? 0.6 : 0.08);   // fast attack, slow release
      const pk = this.pk[i];
      if (this.lv[i] >= pk.v) { pk.v = this.lv[i]; pk.t = now; }
      else if (now - pk.t > 1200) pk.v = Math.max(this.lv[i], pk.v - 0.4);
      const pct = v => ((Math.min(METER_MAX, Math.max(METER_MIN, v)) - METER_MIN) / (METER_MAX - METER_MIN)) * 100;
      this.masks[i].style.height = `${100 - pct(this.lv[i])}%`;   // mask over a fixed colour scale
      this.peaks[i].style.bottom = `${pct(pk.v)}%`;
    });
  }
}
