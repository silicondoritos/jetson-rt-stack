// =============================================================================
// web/players.js   the <video>-element delivery paths of the viewer
// =============================================================================
// Each player plays one relay stream into a <video> and reports how far behind
// capture its playhead is, from timestamps the relay put in the media itself:
//   MsePlayer   WebSocket, one CMAF fragment per frame (/ws?fmt=cmaf) into a
//               SourceBuffer in 'sequence' mode; wall clock from each
//               fragment's prft box; a live-edge controller keeps the buffer
//               short (rate nudge, then a jump).
//   HlsPlayer   LL-HLS through hls.js (or native HLS on Safari/iOS); wall clock
//               from EXT-X-PROGRAM-DATE-TIME.
//   DashPlayer  DASH through dash.js; latency from the MPD's
//               availabilityStartTime and UTCTiming (/time on the relay).
//   VodPlayer   a recording window (/rec/NAME/index.m3u8?from=&to=) through
//               hls.js, with the same PROGRAM-DATE-TIME mapping.
// Players expose start(), stop(), behindMs(mediaTime, relayWallNow) and
// info() (HUD lines). The libraries load on first use: ./vendor/ first, for
// offline sites, then the pinned CDN build with subresource integrity.
// =============================================================================
import { TYPE, FLAG, parseFrame } from "./wire.js";

const LIBS = {
  hls: { global: "Hls", file: "hls.min.js", url: "https://cdn.jsdelivr.net/npm/hls.js@1.7.4/dist/hls.min.js",
         sri: "sha384-p9vgU/7IYJWd3I4STrtqxqR/2cAQlhIX7D/HrTnIMEjjcUox165b7se7sxmm3zDg" },
  dash: { global: "dashjs", file: "dash.all.min.js", url: "https://cdn.jsdelivr.net/npm/dashjs@4.7.4/dist/dash.all.min.js",
          sri: "sha384-fl7i8WZxcPlF9b1503+Gm+izr/2hpilydj0i/DlQTIafROZ1NP4rAWjyl6p3s1ev" },
};
const loading = {};

function script(src, integrity) {
  return new Promise((resolve, reject) => {
    const s = document.createElement("script");
    s.src = src;
    if (integrity) { s.integrity = integrity; s.crossOrigin = "anonymous"; }
    s.onload = resolve;
    s.onerror = () => { s.remove(); reject(new Error(`could not load ${src}`)); };
    document.head.appendChild(s);
  });
}

export function loadLib(name) {
  const l = LIBS[name];
  if (window[l.global]) return Promise.resolve(window[l.global]);
  loading[name] ??= script(`vendor/${l.file}`)
    .catch(() => script(l.url, l.sri))
    .then(() => window[l.global]);
  return loading[name];
}

export function withToken(url, token) {
  if (!token) return url;
  const u = new URL(url, location.href);
  if (!u.searchParams.has("t")) u.searchParams.set("t", token);
  return u.toString();
}

const fmt = (x, d = 2) => (Number.isFinite(x) ? x.toFixed(d) : "--");

function bufferedAhead(video) {
  const b = video.buffered;
  return b.length ? b.end(b.length - 1) - video.currentTime : 0;
}

// ---------------------------------------------------------------- MSE over WS
const be32 = (u8, i) => ((u8[i] << 24) | (u8[i + 1] << 16) | (u8[i + 2] << 8) | u8[i + 3]) >>> 0;
const NTP_UNIX_S = 2208988800;

// Codec string from the avcC in an init segment: avc1.PPCCLL.
export function codecFromInit(u8) {
  for (let i = 4; i + 8 < u8.length; i++)
    if (u8[i] === 0x61 && u8[i + 1] === 0x76 && u8[i + 2] === 0x63 && u8[i + 3] === 0x43)
      return "avc1." + [u8[i + 5], u8[i + 6], u8[i + 7]].map((b) => b.toString(16).padStart(2, "0")).join("").toUpperCase();
  return null;
}

// Capture wall clock (Unix ms) from the first prft box of a chunk, or NaN.
export function prftWallMs(u8) {
  for (let off = 0; off + 8 <= u8.length; ) {
    const size = be32(u8, off);
    if (size < 8 || off + size > u8.length) break;
    if (u8[off + 4] === 0x70 && u8[off + 5] === 0x72 && u8[off + 6] === 0x66 && u8[off + 7] === 0x74 && size >= 24)
      return (be32(u8, off + 16) - NTP_UNIX_S) * 1000 + (be32(u8, off + 20) / 4294967296) * 1000;
    off += size;
  }
  return NaN;
}

export class MsePlayer {
  constructor(video, { wsUrl, onControl }) {
    Object.assign(this, { video, wsUrl, onControl });
    this.queue = [];
    this.map = [];  // [mediaStart s, capture wall ms] per appended fragment
    this.stats = { chunks: 0, dropped: 0, jumps: 0, errors: 0 };
    this.codec = null;
  }

  start() {
    this.ms = new MediaSource();
    this.objUrl = URL.createObjectURL(this.ms);
    this.video.src = this.objUrl;
    this.ms.addEventListener("sourceopen", () => this.pump(), { once: true });
    this.ws = new WebSocket(this.wsUrl);
    this.ws.binaryType = "arraybuffer";
    this.ws.onmessage = (ev) => {
      const f = parseFrame(ev.data);
      if (!f) return;
      if (f.type === TYPE.CMAF) this.push(f);
      else this.onControl(f);
    };
    this.ws.onclose = () => this.onClose?.();
    return this.ws;
  }

  stop() {
    this.ws.onclose = null;
    this.ws.close();
    this.queue = [];
    this.video.removeAttribute("src");
    this.video.load();
    URL.revokeObjectURL(this.objUrl);
  }

  push(f) {
    const key = (f.flags & FLAG.KEY) !== 0;
    this.stats.chunks++;
    if (!this.sb && !key) return;  // the first append must carry the init segment
    // More than ~1.5 s waiting (a stalled tab, a slow device): drop to the next
    // IDR instead of playing the backlog late.
    if (this.queue.length > 45 || (this.waitKey && !key)) {
      if (!key) { this.waitKey = true; this.stats.dropped++; return; }
      this.stats.dropped += this.queue.length;
      this.queue = [];
    }
    this.waitKey = false;
    this.queue.push(f.payload);
    this.pump();
  }

  pump() {
    if (this.ms.readyState !== "open" || !this.queue.length) return;
    const head = this.queue[0];
    if (!this.sb) {
      this.codec = codecFromInit(head);
      const type = `video/mp4; codecs="${this.codec}"`;
      if (!this.codec || !MediaSource.isTypeSupported(type)) { this.stats.errors++; this.queue.shift(); return; }
      this.sb = this.ms.addSourceBuffer(type);
      this.sb.mode = "sequence";
      this.sb.addEventListener("updateend", () => this.onAppended());
      this.sb.addEventListener("error", () => this.stats.errors++);
    }
    if (this.sb.updating) return;
    const c = codecFromInit(head);
    if (c && c !== this.codec && this.sb.changeType) {  // new SPS mid-stream: profile or level changed
      this.sb.changeType(`video/mp4; codecs="${c}"`);
      this.codec = c;
    }
    this.queue.shift();
    const b = this.video.buffered;
    this.pendingAt = b.length ? b.end(b.length - 1) : 0;
    this.pendingWall = prftWallMs(head);
    try {
      this.sb.appendBuffer(head);
    } catch (e) {
      this.stats.errors++;  // QuotaExceeded: trim and resume on the next IDR
      this.waitKey = true;
      this.trim(0);
    }
  }

  onAppended() {
    if (Number.isFinite(this.pendingWall)) {
      this.map.push([this.pendingAt, this.pendingWall]);
      if (this.map.length > 900) this.map.splice(0, 300);
    }
    const v = this.video;
    const b = v.buffered;
    if (b.length) {
      const end = b.end(b.length - 1);
      if (v.paused && end > 0) v.play().catch(() => {});
      const lag = end - v.currentTime;
      // Live-edge controller: a frame or two of buffer is all a steady stream
      // needs. Speed up gently when behind, jump when far behind.
      if (lag > 1.0) { v.currentTime = Math.max(b.start(b.length - 1), end - 0.08); this.stats.jumps++; }
      else v.playbackRate = lag > 0.25 ? 1.1 : 1.0;
      if (v.currentTime - b.start(0) > 15) this.trim(v.currentTime - 5);
    }
    this.pump();
  }

  trim(before) {
    if (!this.sb || this.sb.updating) return;
    const b = this.video.buffered;
    if (b.length && b.start(0) < before) this.sb.remove(b.start(0), before);
  }

  behindMs(mediaTime, wallNow) {
    const m = this.map;
    if (!m.length) return NaN;
    let lo = 0, hi = m.length - 1;
    while (lo < hi) {
      const mid = (lo + hi + 1) >> 1;
      if (m[mid][0] <= mediaTime + 1e-4) lo = mid; else hi = mid - 1;
    }
    return wallNow - (m[lo][1] + (mediaTime - m[lo][0]) * 1000);
  }

  info() {
    const s = this.stats;
    return [
      ["buffer", `${fmt(bufferedAhead(this.video) * 1000, 0)} ms ahead · rate ${fmt(this.video.playbackRate, 2)}`],
      ["mse", `${s.chunks} chunks · ${s.jumps} jumps · ${s.dropped} dropped · ${s.errors} errors`],
    ];
  }
}

// ------------------------------------------------------------------ HLS / VOD
export class HlsPlayer {
  constructor(video, { url, token, live = true }) {
    Object.assign(this, { video, url, token, live });
    this.stats = { errors: 0, recovered: 0 };
  }

  async start() {
    const v = this.video;
    const Hls = await loadLib("hls").catch(() => null);
    if (!Hls || !Hls.isSupported()) {
      if (!v.canPlayType("application/vnd.apple.mpegurl")) throw new Error("no MSE and no native HLS in this browser");
      this.native = true;  // Safari / iOS: the OS player does LL-HLS itself
      v.src = withToken(this.url, this.token);
      v.play().catch(() => {});
      return;
    }
    const token = this.token;
    this.hls = new Hls({
      lowLatencyMode: this.live,
      backBufferLength: this.live ? 4 : 30,
      maxLiveSyncPlaybackRate: 1.2,  // catch up by speeding up, not by seeking
      xhrSetup: (xhr, u) => { if (token) xhr.open("GET", withToken(u, token), true); },
    });
    this.hls.on(Hls.Events.ERROR, (_, d) => {
      this.stats.errors++;
      if (!d.fatal) return;
      this.stats.recovered++;
      if (d.type === Hls.ErrorTypes.MEDIA_ERROR) this.hls.recoverMediaError();
      else setTimeout(() => this.hls?.startLoad(), 500);
    });
    this.hls.on(Hls.Events.MANIFEST_PARSED, () => v.play().catch(() => {}));
    this.hls.loadSource(withToken(this.url, token));
    this.hls.attachMedia(v);
  }

  stop() {
    this.hls?.destroy();
    this.hls = null;
    this.video.removeAttribute("src");
    this.video.load();
  }

  playheadWall(mediaTime) {
    if (this.hls) return this.hls.playingDate?.getTime() ?? NaN;
    const d = this.video.getStartDate?.();  // native HLS: PROGRAM-DATE-TIME of media time 0
    return d && Number.isFinite(d.getTime()) ? d.getTime() + mediaTime * 1000 : NaN;
  }

  behindMs(mediaTime, wallNow) { return wallNow - this.playheadWall(mediaTime); }

  info() {
    const h = this.hls;
    const lines = [["buffer", `${fmt(bufferedAhead(this.video) * 1000, 0)} ms ahead · rate ${fmt(this.video.playbackRate, 2)}`]];
    if (h && this.live) lines.push(["hls.js", `target ${fmt(h.targetLatency, 2)} s · edge ${fmt(h.latency, 2)} s · ${this.stats.errors} errors`]);
    else if (h) lines.push(["recording", this.video.duration ? `${fmt(this.video.currentTime, 1)} / ${fmt(this.video.duration, 1)} s` : "loading"]);
    else lines.push(["hls", "native player"]);
    return lines;
  }
}

// ----------------------------------------------------------------------- DASH
export class DashPlayer {
  constructor(video, { url, token }) {
    Object.assign(this, { video, url, token });
    this.stats = { errors: 0 };
  }

  async start() {
    const dashjs = await loadLib("dash");
    const p = (this.p = dashjs.MediaPlayer().create());
    p.updateSettings({
      streaming: {
        delay: { liveDelay: 2.0 },  // two 1 s segments: the MPD has no chunked availability
        liveCatchup: { enabled: true, maxDrift: 2.0, playbackRate: { min: -0.2, max: 0.2 } },
        buffer: { fastSwitchEnabled: false },
      },
    });
    const token = this.token;
    if (token) p.extend("RequestModifier", () => ({ modifyRequestURL: (u) => withToken(u, token), modifyRequestHeader: (x) => x }), true);
    p.on(dashjs.MediaPlayer.events.ERROR, () => this.stats.errors++);
    p.initialize(this.video, withToken(this.url, token), true);
  }

  stop() {
    this.p?.reset();
    this.p = null;
  }

  behindMs() {
    const l = this.p?.getCurrentLiveLatency?.();
    return Number.isFinite(l) && l > 0 ? l * 1000 : NaN;
  }

  info() {
    return [
      ["buffer", `${fmt(bufferedAhead(this.video) * 1000, 0)} ms ahead · rate ${fmt(this.video.playbackRate, 2)}`],
      ["dash.js", `target ${fmt(this.p?.getTargetLiveDelay?.(), 2)} s · ${this.stats.errors} errors`],
    ];
  }
}

// --------------------------------------------------------------- WebRTC (WHEP)
// One POST: our SDP offer in, the relay's answer out. The relay is ICE-lite with
// a host candidate in the answer, so there is no trickle and no STUN server.
export class WhepPlayer {
  constructor(video, { url, token }) {
    Object.assign(this, { video, url, token });
    this.stats = { state: "new", lost: 0, nack: 0, pli: 0, jitterMs: NaN, bufferMs: NaN, freezes: 0, dropped: 0, kbps: NaN, codec: null };
    this.codec = null;
  }

  async start() {
    if (!("RTCPeerConnection" in window)) throw new Error("no WebRTC in this browser");
    const pc = (this.pc = new RTCPeerConnection({ bundlePolicy: "max-bundle" }));
    const tr = pc.addTransceiver("video", { direction: "recvonly" });
    pc.ontrack = (e) => {
      // Ask for no jitter buffer beyond what decoding needs; the relay asks the same per packet (playout-delay).
      try { e.receiver.jitterBufferTarget = 0; } catch {}
      this.video.srcObject = e.streams[0] ?? new MediaStream([e.track]);
      this.video.play().catch(() => {});
    };
    pc.onconnectionstatechange = () => {
      this.stats.state = pc.connectionState;
      if (pc.connectionState === "failed" || pc.connectionState === "closed") this.onClose?.();
    };
    await pc.setLocalDescription(await pc.createOffer());
    const headers = { "Content-Type": "application/sdp" };
    if (this.token) headers.Authorization = `Bearer ${this.token}`;
    const r = await fetch(this.url, { method: "POST", headers, body: pc.localDescription.sdp });
    if (r.status !== 201) throw new Error(`WebRTC: ${r.status} ${(await r.text()).trim()}`);
    const loc = r.headers.get("Location");
    this.resource = loc ? new URL(loc, this.url).href : null;
    if (this.pc !== pc) return this.#leave();  // stopped while the request was in flight
    await pc.setRemoteDescription({ type: "answer", sdp: await r.text() });
    this.receiver = tr.receiver;
    this.timer = setInterval(() => this.#poll(), 500);
  }

  #leave() {
    if (!this.resource) return;
    const headers = this.token ? { Authorization: `Bearer ${this.token}` } : {};
    fetch(this.resource, { method: "DELETE", headers, keepalive: true }).catch(() => {});
    this.resource = null;
  }

  async #poll() {
    const pc = this.pc;
    if (!pc) return;
    const rep = await pc.getStats().catch(() => null);
    if (!rep || pc !== this.pc) return;
    for (const s of rep.values()) {
      if (s.type !== "inbound-rtp" || s.kind !== "video") continue;
      const p = this.prev;
      if (p && s.timestamp > p.timestamp) {
        this.stats.kbps = ((s.bytesReceived - p.bytesReceived) * 8) / (s.timestamp - p.timestamp);
        const n = s.jitterBufferEmittedCount - p.jitterBufferEmittedCount;
        if (n > 0) this.stats.bufferMs = ((s.jitterBufferDelay - p.jitterBufferDelay) / n) * 1000;
      }
      this.prev = s;
      Object.assign(this.stats, { lost: s.packetsLost, nack: s.nackCount, pli: s.pliCount, jitterMs: s.jitter * 1000,
                                  freezes: s.freezeCount ?? 0, dropped: s.framesDropped ?? 0 });
      const c = rep.get(s.codecId);
      if (c) this.codec = `${c.mimeType.split("/")[1]} ${(/profile-level-id=([0-9a-f]+)/i.exec(c.sdpFmtpLine ?? "") ?? [])[1] ?? ""}`.trim();
    }
  }

  stop() {
    clearInterval(this.timer);
    this.#leave();
    this.pc?.close();
    this.pc = null;
    this.video.srcObject = null;
  }

  // The relay starts RTP time at (capture wall clock ms * 90) mod 2^32, so the timestamp of the frame on
  // screen is its capture time, once unwrapped to the wrap nearest to now.
  behindMs(_mediaTime, wallNow, md) {
    if (!Number.isFinite(md?.rtpTimestamp)) return NaN;
    const span = 2 ** 32;
    let d = (Math.round(wallNow * 90) - md.rtpTimestamp) % span;
    if (d < 0) d += span;
    if (d > span / 2) d -= span;
    return d / 90;
  }

  info() {
    const s = this.stats;
    return [
      ["webrtc", `${s.state} · ${fmt(s.kbps, 0)} kbps · jitter ${fmt(s.jitterMs, 1)} ms · buffer ${fmt(s.bufferMs, 0)} ms`],
      ["loss", `${s.lost} lost · ${s.nack} NACK · ${s.pli} PLI · ${s.freezes} freezes · ${s.dropped} dropped`],
    ];
  }
}
