// =============================================================================
// web/viewer.js   low-latency browser viewer for jrt-relay
// =============================================================================
// WebSocket (one JRT1 frame per message) -> WebCodecs VideoDecoder -> canvas.
// No jitter buffer and no <video> element: each decoded frame is drawn the
// moment it exists, which is the whole point of the pipeline.
//
// Latency is attributed per hop:
//   uplink    device -> relay   (stamped by the relay into every frame)
//   downlink  relay -> browser  (our own NTP-style sync with the relay)
//   decode    chunk handed to the decoder -> frame out
//   glass-to-glass (press M): decode the visual timestamp in the picture,
//             e.g. the camera filming web/stamp.html on this same screen.
// Objects (jrt-track via jrt-push) are drawn on a separate overlay canvas, so
// boxes are never burned into the video.
// =============================================================================
import { TYPE, FLAG, parseFrame, pingFrame, parsePing, codecFromAnnexB, ClockSync, Window } from "./wire.js";
import { decodeImageData, nowWallMs, ageMs } from "./stamp.js";

const params = new URLSearchParams(location.search);
const $ = (id) => document.getElementById(id);
const video = $("video"), overlay = $("overlay"), hud = $("hud"), msg = $("msg");
const vctx = video.getContext("2d", { alpha: false, desynchronized: true, willReadFrequently: params.has("measure") });
const octx = overlay.getContext("2d");

const state = {
  measure: params.has("measure"),
  showObjects: params.get("objects") !== "0",
  showStats: params.get("stats") !== "0",
  connected: false,
  codec: null,
  meta: null,
  relayStats: null,
  objects: null,
  objectsAt: 0,
  frames: 0,
  disconts: 0,
  catchup: 0,
  decoderSkips: 0,
  decodeErrors: 0,
  bytes: [],
  g2gReads: 0,
  g2gMisses: 0,
};
const sync = new ClockSync();
const win = { up: new Window(), down: new Window(), decode: new Window(), transport: new Window(), g2g: new Window(), fps: [] };

let ws = null, decoder = null, needKey = true, pingId = 0, pingTimer = null, backoff = 250;
let decoderWarm = false; // true once the decoder has produced a frame since (re)configure
const pending = new Map();
const nowNs = () => performance.now() * 1e6;

function resetDecoder() {
  if (decoder && decoder.state !== "closed") decoder.close();
  decoder = null;
  decoderWarm = false;
  needKey = true;
  pending.clear();
}

function ensureDecoder(codec) {
  if (!("VideoDecoder" in window)) {
    msg.textContent = window.isSecureContext
      ? "This browser has no WebCodecs VideoDecoder (use a recent Chrome, Edge or Safari)."
      : "WebCodecs needs a secure context: open this page via https (TLS proxy), via localhost " +
        "(e.g. ssh -L 8080:localhost:8080 <relay-host>), or see docs/JRT_TOOLKIT.md.";
    return false;
  }
  if (decoder && state.codec === codec) return true;
  resetDecoder();
  state.codec = codec;
  decoder = new VideoDecoder({ output: onFrame, error: (e) => { state.decodeErrors++; console.warn("decoder:", e); resetDecoder(); } });
  // No `description`: the bitstream is Annex-B with SPS/PPS in every IDR.
  decoder.configure({ codec, optimizeForLatency: true });
  return true;
}

function onFrame(frame) {
  decoderWarm = true;
  const info = pending.get(frame.timestamp);
  pending.delete(frame.timestamp);
  if (!info || info.catchup) return frame.close();
  const now = performance.now();
  win.decode.add(now - info.rx);
  if (video.width !== frame.displayWidth || video.height !== frame.displayHeight) {
    video.width = overlay.width = frame.displayWidth;
    video.height = overlay.height = frame.displayHeight;
  }
  vctx.drawImage(frame, 0, 0);
  frame.close();
  state.frames++;
  win.fps.push(now);
  if (state.measure) {
    const v = decodeImageData(vctx.getImageData(0, 0, video.width, video.height), Math.max(1, (video.height / 240) | 0), 2);
    if (v === null) state.g2gMisses++;
    else {
      state.g2gReads++;
      const age = ageMs(nowWallMs(), v);
      if (age >= 0 && age < 10000) win.g2g.add(age);
    }
  }
  drawObjects();
  msg.classList.add("hidden");
}

function color(cls) {
  const h = (cls * 137.508) % 360; // golden angle: neighbouring classes get distant hues
  return `hsl(${h} 75% 60%)`;
}

function drawObjects() {
  octx.clearRect(0, 0, overlay.width, overlay.height);
  if (!state.showObjects || !state.objects) return;
  const age = performance.now() - state.objectsAt;
  if (age > 1000) return;
  const W = overlay.width, H = overlay.height;
  octx.lineWidth = Math.max(2, W / 640);
  octx.font = `${Math.max(12, (W / 90) | 0)}px ui-monospace, Menlo, monospace`;
  octx.textBaseline = "bottom";
  for (const o of state.objects.objects || []) {
    if (!Array.isArray(o.box) || o.box.length !== 4) continue;
    const [x0, y0, x1, y1] = o.box;
    const x = x0 * W, y = y0 * H, w = (x1 - x0) * W, h = (y1 - y0) * H;
    const c = color(o.cls | 0);
    octx.strokeStyle = c;
    octx.setLineDash(o.coast ? [6, 6] : []);
    octx.strokeRect(x, y, w, h);
    const dist = typeof o.dist_m === "number" ? ` ${o.dist_m.toFixed(1)}m` : "";
    const label = `#${o.id} ${String(o.label ?? o.cls).slice(0, 24)} ${(o.score * 100) | 0}%${dist}`;
    const tw = octx.measureText(label).width + 8;
    const th = 18 + W / 200;
    const lx = Math.max(0, Math.min(x, W - tw));          // keep the label on screen
    const ly = y - th >= 0 ? y : Math.min(H, y + th);     // above the box, or inside at the top edge
    octx.setLineDash([]);
    octx.fillStyle = "rgba(0,0,0,.65)";
    octx.fillRect(lx, ly - th, tw, th);
    octx.fillStyle = c;
    octx.fillText(label, lx + 4, ly - 2);
  }
}

function onVideo(f) {
  const key = (f.flags & FLAG.KEY) !== 0;
  const catchup = (f.flags & FLAG.CATCHUP) !== 0;
  if (f.flags & FLAG.DISCONT) state.disconts++;
  const rx = performance.now();
  if (!catchup) {
    state.bytes.push([rx, f.len]);
    if (sync.valid) {
      const down = (nowNs() - sync.toLocal(f.relayNs)) / 1e6;
      win.down.add(down);
      if (f.uplinkUs >= 0) {
        win.up.add(f.uplinkUs / 1000);
        win.transport.add(f.uplinkUs / 1000 + down);
      }
    }
  } else state.catchup++;
  if (key && (!decoder || needKey)) {
    const codec = codecFromAnnexB(f.payload) || state.codec || "avc1.42E01F";
    if (!ensureDecoder(codec)) return;
  }
  if (!decoder) return;
  if (needKey && !key) return;
  // Falling behind: the decoder queue is backing up. Skip to the next IDR
  // rather than let latency accumulate.
  // Exempt: catch-up frames (a burst by design) and a decoder still initializing
  // (frames queue up until the first output, which is not a backlog).
  if (!key && !catchup && decoderWarm && decoder.decodeQueueSize > 3) {
    state.decoderSkips++;
    needKey = true;
    return;
  }
  needKey = false;
  const ts = f.seq * 1000; // microseconds, monotonic per stream
  pending.set(ts, { rx, catchup });
  try {
    decoder.decode(new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp: ts, data: f.payload }));
  } catch (e) {
    state.decodeErrors++;
    resetDecoder();
  }
}

function onMessage(ev) {
  const f = parseFrame(ev.data);
  if (!f) return;
  switch (f.type) {
    case TYPE.VIDEO: return onVideo(f);
    case TYPE.PONG: {
      const p = parsePing(f.payload);
      if (p) sync.add(p.t1, p.t2, p.t3, nowNs());
      return;
    }
    case TYPE.META:
      try { state.meta = JSON.parse(new TextDecoder().decode(f.payload)); } catch {}
      if (state.meta?.codec && state.meta.codec !== state.codec) resetDecoder();
      return;
    case TYPE.STATS:
      try { state.relayStats = JSON.parse(new TextDecoder().decode(f.payload)); } catch {}
      return;
    case TYPE.OBJECTS:
      try {
        state.objects = JSON.parse(new TextDecoder().decode(f.payload));
        state.objectsAt = performance.now();
      } catch {}
      return;
  }
}

function connect() {
  const proto = location.protocol === "https:" ? "wss://" : "ws://";
  const host = params.get("relay") || location.host;
  const tok = params.get("t");
  ws = new WebSocket(`${proto}${host}/ws${tok ? "?t=" + encodeURIComponent(tok) : ""}`);
  ws.binaryType = "arraybuffer";
  ws.onopen = () => {
    state.connected = true;
    backoff = 250;
    msg.textContent = "waiting for video…";
    pingTimer = setInterval(() => ws.readyState === 1 && ws.send(pingFrame(++pingId, nowNs())), 500);
  };
  ws.onmessage = onMessage;
  ws.onclose = () => {
    state.connected = false;
    clearInterval(pingTimer);
    resetDecoder();
    msg.classList.remove("hidden");
    msg.textContent = `disconnected, retrying in ${(backoff / 1000).toFixed(1)} s…`;
    setTimeout(connect, backoff);
    backoff = Math.min(backoff * 2, 4000);
  };
}

const fmt = (x, d = 1) => (Number.isFinite(x) ? x.toFixed(d) : "--");
const pair = (w) => `p50 ${fmt(w.pct(0.5), 2).padStart(6)}  p95 ${fmt(w.pct(0.95), 2).padStart(6)} ms`;

function snapshot() {
  const now = performance.now();
  win.fps = win.fps.filter((t) => now - t < 1000);
  state.bytes = state.bytes.filter(([t]) => now - t < 1000);
  const kbps = (state.bytes.reduce((a, [, n]) => a + n, 0) * 8) / 1000;
  const r = state.relayStats;
  return {
    connected: state.connected, codec: state.codec, size: [video.width, video.height],
    fps: win.fps.length, kbps, frames: state.frames, catchup: state.catchup, disconts: state.disconts,
    decoderSkips: state.decoderSkips, decodeErrors: state.decodeErrors,
    uplink: { p50: win.up.pct(0.5), p95: win.up.pct(0.95), n: win.up.n },
    downlink: { p50: win.down.pct(0.5), p95: win.down.pct(0.95), n: win.down.n },
    decode: { p50: win.decode.pct(0.5), p95: win.decode.pct(0.95), n: win.decode.n },
    transport: { p50: win.transport.pct(0.5), p95: win.transport.pct(0.95), n: win.transport.n },
    g2g: { p50: win.g2g.pct(0.5), p95: win.g2g.pct(0.95), n: win.g2g.n, reads: state.g2gReads, misses: state.g2gMisses },
    objects: state.objects?.objects?.length ?? 0,
    objectsAgeMs: state.objects ? now - state.objectsAt : null,
    rttMs: sync.valid ? sync.rtt / 1e6 : null,
    relay: r,
  };
}
window.__jrt = { snapshot };

function renderHud() {
  if (!state.showStats) return hud.classList.add("hidden");
  hud.classList.remove("hidden");
  const s = snapshot();
  const live = s.connected ? (s.fps > 0 ? '<span class="ok">● live</span>' : '<span class="warn">● no video</span>') : '<span class="bad">● offline</span>';
  const r = s.relay;
  const src = state.meta?.source ? ` from ${state.meta.source}` : "";
  const lines = [
    `${live}  ${s.codec ?? ""} ${s.size[0]}x${s.size[1]}${src}`,
    `<span class="k">fps</span> ${String(s.fps).padStart(3)}   <span class="k">kbps</span> ${fmt(s.kbps, 0)}`,
    `<span class="k">uplink       </span>${pair(win.up)}`,
    `<span class="k">downlink     </span>${pair(win.down)}`,
    `<span class="k">transport    </span>${pair(win.transport)}`,
    `<span class="k">decode       </span>${pair(win.decode)}`,
    state.measure
      ? `<span class="k">glass2glass  </span>${pair(win.g2g)}  <span class="k">(${s.g2g.reads} reads)</span>`
      : `<span class="k">glass2glass   press M, then film stamp.html</span>`,
    `<span class="k">drops</span> relay ${r?.you?.dropped ?? 0} · skip ${s.decoderSkips} · discont ${s.disconts}`,
    `<span class="k">objects</span> ${s.objects}${s.objectsAgeMs !== null ? ` (${fmt(s.objectsAgeMs, 0)} ms old)` : ""}`,
    r ? `<span class="k">relay</span> ${r.viewers} viewer(s) · ingest ${fmt(r.ingest.fps)} fps · rtt ${fmt(s.rttMs, 2)} ms` : "",
  ];
  hud.innerHTML = lines.filter(Boolean).join("\n");
}

addEventListener("keydown", (e) => {
  const k = e.key.toLowerCase();
  if (k === "s") state.showStats = !state.showStats;
  if (k === "o") { state.showObjects = !state.showObjects; drawObjects(); }
  if (k === "m") state.measure = !state.measure;
  if (k === "f") document.fullscreenElement ? document.exitFullscreen() : document.documentElement.requestFullscreen();
});

setInterval(renderHud, 250);
connect();
