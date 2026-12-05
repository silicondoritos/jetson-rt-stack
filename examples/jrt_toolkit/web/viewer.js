// =============================================================================
// web/viewer.js   browser viewer for jrt-relay: one stream, five ways to play it
// =============================================================================
//   [1] webcodecs  WebSocket (one JRT1 frame per message) -> VideoDecoder ->
//                  canvas. No jitter buffer, no <video>: a frame is drawn the
//                  moment it is decoded. The lowest-latency path.
//   [2] mse        WebSocket, one CMAF fragment per frame -> MediaSource.
//                  Works where WebCodecs does not (older Safari, iPadOS).
//   [3] ll-hls     LL-HLS (hls.js, or native on Safari/iOS): CDN-cacheable.
//   [4] dash       DASH (dash.js) over the same CMAF objects.
//   [5] rec        recordings (VOD playlist over a time window).
//   [6] webrtc     WHEP: SRTP over UDP into RTCPeerConnection; loss is repaired by
//                  NACK instead of stalling the stream behind it.
// ?s=NAME picks the stream (default "live"), ?mode= the path, ?t= the token,
// ?relay=HOST:PORT a relay on another origin.
//
// "behind live" is the same measure on every path: relay wall clock now minus
// the capture wall clock of the frame on screen (prft in MSE fragments,
// PROGRAM-DATE-TIME in HLS, availabilityStartTime in DASH, uplink + downlink +
// decode on the WebCodecs path). Glass-to-glass (press M) reads the visual
// timestamp in the picture instead, which needs no clocks at all: film
// stamp.html with the camera, or publish jrt-synth, whose frames carry it.
// Objects (jrt-track via jrt-push) are drawn on an overlay, never into video.
// =============================================================================
import { TYPE, FLAG, parseFrame, pingFrame, parsePing, codecFromAnnexB, ClockSync, Window } from "./wire.js";
import { decodeImageData, nowWallMs, ageMs } from "./stamp.js";
import { MsePlayer, HlsPlayer, DashPlayer, WhepPlayer, withToken } from "./players.js";

const MODES = ["webcodecs", "mse", "ll-hls", "dash", "rec", "webrtc"];
const params = new URLSearchParams(location.search);
const $ = (id) => document.getElementById(id);
const canvas = $("video"), player = $("player"), overlay = $("overlay"), hud = $("hud"), msg = $("msg");
const vctx = canvas.getContext("2d", { alpha: false, desynchronized: true, willReadFrequently: params.has("measure") });
const octx = overlay.getContext("2d");
const grab = document.createElement("canvas");  // <video> frames are copied here to read the stamp
const gctx = grab.getContext("2d", { willReadFrequently: true });

const relayHost = params.get("relay") || location.host;
const httpBase = `${location.protocol}//${relayHost}`;
const wsBase = `${location.protocol === "https:" ? "wss" : "ws"}://${relayHost}`;
const token = params.get("t") || "";
if (token && !params.get("relay")) document.cookie = `jrt_t=${encodeURIComponent(token)}; path=/; SameSite=Strict`;

const state = {
  stream: params.get("s") || "live",
  mode: MODES.includes(params.get("mode")) ? params.get("mode") : "webcodecs",
  measure: params.has("measure"),
  showObjects: params.get("objects") !== "0",
  showStats: params.get("stats") !== "0",
  connected: false, codec: null, meta: null, relayStats: null, objects: null, objectsAt: 0,
  frames: 0, disconts: 0, catchup: 0, decoderSkips: 0, decodeErrors: 0, bytes: [],
  g2gReads: 0, g2gMisses: 0, error: null, recFrom: Number(params.get("from")) || 0,
};
const sync = new ClockSync();
const newWindows = () => ({ up: new Window(), down: new Window(), decode: new Window(), transport: new Window(),
                            behind: new Window(), g2g: new Window(), fps: [] });
let win = newWindows();
let wallOffset = 0;  // relay wall clock - this browser's wall clock, ms
const relayWallNow = () => nowWallMs() + wallOffset;

let ws = null, decoder = null, needKey = true, pingId = 0, pingTimer = null, backoff = 250, retryTimer = null;
let decoderWarm = false, active = null, generation = 0;
const pending = new Map();
const nowNs = () => performance.now() * 1e6;

// ------------------------------------------------------------- wall clock sync
// Behind-live compares capture time (relay clock) with now (this clock); on
// another machine the two differ. /time is the relay's wall clock; the sample
// with the smallest round trip bounds the error by half of it.
async function syncWall() {
  let best = null;
  for (let i = 0; i < 5; i++) {
    const t0 = nowWallMs();
    try {
      const r = await fetch(`${httpBase}/time`, { cache: "no-store" });
      const relay = Date.parse(await r.text());
      const t1 = nowWallMs();
      if (Number.isFinite(relay) && (!best || t1 - t0 < best.rtt)) best = { rtt: t1 - t0, off: relay - (t0 + t1) / 2 };
    } catch { return; }
  }
  if (best) { wallOffset = best.off; state.wallRtt = best.rtt; }
}

// --------------------------------------------------------- WebCodecs (canvas)
function resetDecoder() {
  if (decoder && decoder.state !== "closed") decoder.close();
  decoder = null;
  decoderWarm = false;
  needKey = true;
  pending.clear();
}

function ensureDecoder(codec) {
  if (!("VideoDecoder" in window)) {
    state.error = window.isSecureContext
      ? "This browser has no WebCodecs VideoDecoder: press 2 (MSE) or 3 (LL-HLS)."
      : "WebCodecs needs a secure context (https, or localhost via ssh -L). Press 2 (MSE) or 3 (LL-HLS) meanwhile.";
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

function fitOverlay(w, h) {
  if (overlay.width !== w || overlay.height !== h) { overlay.width = w; overlay.height = h; }
}

function readStamp(src, w, h, ctx) {
  const v = decodeImageData(ctx.getImageData(0, 0, w, h), Math.max(1, (h / 240) | 0), 2);
  if (v === null) return state.g2gMisses++;
  state.g2gReads++;
  const age = ageMs(nowWallMs(), v);
  if (age >= 0 && age < 30000) win.g2g.add(age);
}

function onFrame(frame) {
  decoderWarm = true;
  const info = pending.get(frame.timestamp);
  pending.delete(frame.timestamp);
  if (!info || info.catchup) return frame.close();
  const now = performance.now();
  win.decode.add(now - info.rx);
  if (Number.isFinite(info.transport)) win.behind.add(info.transport + (now - info.rx));
  if (canvas.width !== frame.displayWidth || canvas.height !== frame.displayHeight) {
    canvas.width = frame.displayWidth;
    canvas.height = frame.displayHeight;
  }
  fitOverlay(canvas.width, canvas.height);
  vctx.drawImage(frame, 0, 0);
  frame.close();
  state.frames++;
  win.fps.push(now);
  if (state.measure) readStamp(canvas, canvas.width, canvas.height, vctx);
  drawObjects();
  msg.classList.add("hidden");
}

function onVideo(f) {
  const key = (f.flags & FLAG.KEY) !== 0;
  const catchup = (f.flags & FLAG.CATCHUP) !== 0;
  if (f.flags & FLAG.DISCONT) state.disconts++;
  const rx = performance.now();
  let transport = NaN;
  if (!catchup) {
    state.bytes.push([rx, f.len]);
    if (sync.valid) {
      const down = (nowNs() - sync.toLocal(f.relayNs)) / 1e6;
      win.down.add(down);
      if (f.uplinkUs >= 0) {
        win.up.add(f.uplinkUs / 1000);
        transport = f.uplinkUs / 1000 + down;
        win.transport.add(transport);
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
  // rather than let latency accumulate. Exempt: catch-up frames (a burst by
  // design) and a decoder still initializing (no output yet is not a backlog).
  if (!key && !catchup && decoderWarm && decoder.decodeQueueSize > 3) {
    state.decoderSkips++;
    needKey = true;
    return;
  }
  needKey = false;
  const ts = f.seq * 1000; // microseconds, monotonic per stream
  pending.set(ts, { rx, catchup, transport });
  try {
    decoder.decode(new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp: ts, data: f.payload }));
  } catch {
    state.decodeErrors++;
    resetDecoder();
  }
}

// Control frames are shared by the WebCodecs and MSE sockets.
function onControl(f) {
  const text = () => new TextDecoder().decode(f.payload);
  switch (f.type) {
    case TYPE.PONG: {
      const p = parsePing(f.payload);
      if (p) sync.add(p.t1, p.t2, p.t3, nowNs());
      return;
    }
    case TYPE.META:
      try { state.meta = JSON.parse(text()); } catch {}
      if (state.mode === "webcodecs" && state.meta?.codec && state.meta.codec !== state.codec) resetDecoder();
      return;
    case TYPE.STATS:
      try { state.relayStats = JSON.parse(text()); } catch {}
      return;
    case TYPE.OBJECTS:
      try { state.objects = JSON.parse(text()); state.objectsAt = performance.now(); } catch {}
      return;
  }
}

function onMessage(ev) {
  const f = parseFrame(ev.data);
  if (!f) return;
  if (f.type === TYPE.VIDEO) return onVideo(f);
  onControl(f);
}

function wsUrl(cmaf) {
  const q = new URLSearchParams({ s: state.stream });
  if (cmaf) q.set("fmt", "cmaf");
  if (token) q.set("t", token);
  return `${wsBase}/ws?${q}`;
}

function socketUp(sock, gen) {
  sock.addEventListener("open", () => {
    if (gen !== generation) return;
    state.connected = true;
    backoff = 250;
    msg.textContent = "waiting for video…";
    pingTimer = setInterval(() => sock.readyState === 1 && sock.send(pingFrame(++pingId, nowNs())), 500);
  });
}

function retry(gen) {
  if (gen !== generation) return;
  state.connected = false;
  clearInterval(pingTimer);
  msg.classList.remove("hidden");
  msg.textContent = `disconnected, retrying in ${(backoff / 1000).toFixed(1)} s…`;
  retryTimer = setTimeout(() => gen === generation && start(), backoff);
  backoff = Math.min(backoff * 2, 4000);
}

// ------------------------------------------------------------ <video> players
// One callback per presented frame, on every <video> path: fps, behind-live
// at that exact media time, and the visual stamp when measuring.
function watchVideo(gen) {
  if (!("requestVideoFrameCallback" in HTMLVideoElement.prototype)) return;
  const tick = (_, md) => {
    if (gen !== generation) return;
    const now = performance.now();
    state.frames++;
    win.fps.push(now);
    const w = player.videoWidth, h = player.videoHeight;
    if (w && h) fitOverlay(w, h);
    if (active?.behindMs) {
      const b = active.behindMs(md.mediaTime, relayWallNow(), md);
      if (Number.isFinite(b) && b > -1000 && (state.mode === "rec" || b < 120000)) win.behind.add(b);
    }
    if (state.measure && w && h) {
      if (grab.width !== w || grab.height !== h) { grab.width = w; grab.height = h; }
      gctx.drawImage(player, 0, 0);
      readStamp(grab, w, h, gctx);
    }
    drawObjects();
    msg.classList.add("hidden");
    player.requestVideoFrameCallback(tick);
  };
  player.requestVideoFrameCallback(tick);
}

// --------------------------------------------------------------- mode switch
function stop() {
  generation++;
  clearTimeout(retryTimer);
  clearInterval(pingTimer);
  if (ws) { ws.onclose = null; ws.close(); ws = null; }
  if (active) { try { active.stop(); } catch {} active = null; }
  resetDecoder();
  state.connected = false;
}

async function start() {
  stop();
  const gen = generation;
  state.error = null;
  const usesCanvas = state.mode === "webcodecs";
  canvas.classList.toggle("hidden", !usesCanvas);
  player.classList.toggle("hidden", usesCanvas);
  msg.classList.remove("hidden");
  msg.textContent = `connecting (${state.mode}, ${state.stream})…`;
  const live = (f) => withToken(`${httpBase}/live/${encodeURIComponent(state.stream)}/${f}`, token);
  try {
    if (state.mode === "webcodecs") {
      ws = new WebSocket(wsUrl(false));
      ws.binaryType = "arraybuffer";
      ws.onmessage = onMessage;
      ws.onclose = () => { resetDecoder(); retry(gen); };
      socketUp(ws, gen);
    } else if (state.mode === "mse") {
      if (!("MediaSource" in window || "ManagedMediaSource" in window)) throw new Error("no MediaSource in this browser: press 3 (LL-HLS)");
      active = new MsePlayer(player, { wsUrl: wsUrl(true), onControl });
      active.onClose = () => retry(gen);
      socketUp(active.start(), gen);
      watchVideo(gen);
    } else if (state.mode === "ll-hls") {
      active = new HlsPlayer(player, { url: live("index.m3u8"), token });
      await active.start();
      state.connected = true;
      watchVideo(gen);
    } else if (state.mode === "dash") {
      active = new DashPlayer(player, { url: live("manifest.mpd"), token });
      await active.start();
      state.connected = true;
      watchVideo(gen);
    } else if (state.mode === "webrtc") {
      active = new WhepPlayer(player, { url: `${httpBase}/whep/${encodeURIComponent(state.stream)}`, token });
      active.onClose = () => retry(gen);
      await active.start();
      state.connected = true;
      backoff = 250;
      watchVideo(gen);
    } else {
      const q = new URLSearchParams();
      if (state.recFrom) q.set("from", String(state.recFrom));
      const url = withToken(`${httpBase}/rec/${encodeURIComponent(state.stream)}/index.m3u8${q.size ? "?" + q : ""}`, token);
      active = new HlsPlayer(player, { url, token, live: false });
      await active.start();
      state.connected = true;
      watchVideo(gen);
    }
  } catch (e) {
    if (gen !== generation) return;
    state.error = String(e.message || e);
    msg.textContent = state.error;
  }
}

function switchTo({ mode = state.mode, stream = state.stream } = {}) {
  const changed = mode !== state.mode || stream !== state.stream;
  state.mode = mode;
  state.stream = stream;
  if (changed) {
    win = newWindows();
    state.frames = state.g2gReads = state.g2gMisses = 0;
    state.meta = state.objects = state.relayStats = null;
    state.codec = null;
  }
  const q = new URLSearchParams(location.search);
  q.set("mode", mode);
  q.set("s", stream);
  history.replaceState(null, "", `?${q}`);
  renderBar();
  start();
}

// ------------------------------------------------------- streams + recordings
let streams = [], recordings = null;
async function refreshLists() {
  const get = (p) => fetch(withToken(`${httpBase}${p}`, token), { cache: "no-store" }).then((r) => (r.ok ? r.json() : null)).catch(() => null);
  const [s, r] = await Promise.all([get("/api/streams"), get("/api/recordings")]);
  if (s?.streams) streams = s.streams;
  recordings = r;
  renderBar();
  renderTimeline();
}

function renderBar() {
  const bar = $("bar");
  const names = new Set(streams.map((s) => s.name));
  names.add(state.stream);
  if (recordings?.streams) Object.keys(recordings.streams).forEach((n) => names.add(n));
  const opts = [...names].sort().map((n) => {
    const s = streams.find((x) => x.name === n);
    const label = s?.live ? `${n}  ${s.width}x${s.height} ${Math.round(s.fps)}fps` : `${n}${s ? "  (idle)" : "  (recorded)"}`;
    return `<option value="${n.replace(/"/g, "")}" ${n === state.stream ? "selected" : ""}>${label}</option>`;
  });
  const sel = bar.querySelector("select");
  if (sel.dataset.opts !== opts.join()) { sel.innerHTML = opts.join(""); sel.dataset.opts = opts.join(); }
  bar.querySelectorAll("button").forEach((b) => b.classList.toggle("on", b.dataset.mode === state.mode));
}

function renderTimeline() {
  const tl = $("timeline");
  const spans = recordings?.streams?.[state.stream];
  if (state.mode !== "rec" || !spans?.length) return tl.classList.add("hidden");
  tl.classList.remove("hidden");
  const t0 = spans[0][0], t1 = Math.max(spans[spans.length - 1][1], t0 + 1);
  const pct = (t) => ((t - t0) / (t1 - t0)) * 100;
  tl.innerHTML =
    spans.map(([a, b]) => `<i style="left:${pct(a)}%;width:${Math.max(0.3, pct(b) - pct(a))}%"></i>`).join("") +
    `<span class="l">${new Date(t0).toLocaleString()}</span><span class="r">${new Date(t1).toLocaleTimeString()}</span>`;
  tl.onclick = (e) => {
    const r = tl.getBoundingClientRect();
    state.recFrom = Math.round(t0 + ((e.clientX - r.left) / r.width) * (t1 - t0));
    start();
  };
}

// ------------------------------------------------------------------- overlay
function color(cls) {
  const h = (cls * 137.508) % 360; // golden angle: neighbouring classes get distant hues
  return `hsl(${h} 75% 60%)`;
}

function drawObjects() {
  octx.clearRect(0, 0, overlay.width, overlay.height);
  if (!state.showObjects || !state.objects) return;
  if (performance.now() - state.objectsAt > 1000) return;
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

// ----------------------------------------------------------------------- HUD
const fmt = (x, d = 1) => (Number.isFinite(x) ? x.toFixed(d) : "--");
const pair = (w) => `p50 ${fmt(w.pct(0.5), 1).padStart(7)}  p95 ${fmt(w.pct(0.95), 1).padStart(7)} ms`;
const pct = (w) => ({ p50: w.pct(0.5), p95: w.pct(0.95), n: w.n });

function snapshot() {
  const now = performance.now();
  win.fps = win.fps.filter((t) => now - t < 1000);
  state.bytes = state.bytes.filter(([t]) => now - t < 1000);
  const kbps = (state.bytes.reduce((a, [, n]) => a + n, 0) * 8) / 1000;
  const video = state.mode === "webcodecs";
  return {
    mode: state.mode, stream: state.stream, connected: state.connected, error: state.error,
    codec: video ? state.codec : active?.codec ?? state.meta?.codec ?? streams.find((x) => x.name === state.stream)?.codec ?? null,
    size: video ? [canvas.width, canvas.height] : [player.videoWidth, player.videoHeight],
    fps: win.fps.length, kbps, frames: state.frames, catchup: state.catchup, disconts: state.disconts,
    decoderSkips: state.decoderSkips, decodeErrors: state.decodeErrors,
    behind: pct(win.behind), uplink: pct(win.up), downlink: pct(win.down), decode: pct(win.decode), transport: pct(win.transport),
    g2g: { ...pct(win.g2g), reads: state.g2gReads, misses: state.g2gMisses },
    objects: state.objects?.objects?.length ?? 0,
    objectsAgeMs: state.objects ? now - state.objectsAt : null,
    rttMs: sync.valid ? sync.rtt / 1e6 : null, wallOffsetMs: wallOffset, wallRttMs: state.wallRtt ?? null,
    player: active?.info ? Object.fromEntries(active.info()) : null,
    relay: state.relayStats,
  };
}
window.__jrt = { snapshot, switchTo, modes: MODES };

function renderHud() {
  if (!state.showStats) return hud.classList.add("hidden");
  hud.classList.remove("hidden");
  const s = snapshot();
  const liveTag = s.error ? '<span class="bad">● error</span>'
    : s.connected ? (s.fps > 0 ? '<span class="ok">● live</span>' : '<span class="warn">● no video</span>') : '<span class="bad">● offline</span>';
  const src = state.meta?.source ? ` from ${state.meta.source}` : "";
  const K = (k) => `<span class="k">${k.padEnd(13)}</span>`;
  const lines = [
    `${liveTag}  ${state.stream} · ${state.mode}  ${s.codec ?? ""} ${s.size[0]}x${s.size[1]}${src}`,
    `${K("fps")}${String(s.fps).padStart(3)}${state.mode === "webcodecs" ? `   <span class="k">kbps</span> ${fmt(s.kbps, 0)}` : ""}`,
    `${K(state.mode === "rec" ? "behind now" : "behind live")}${pair(win.behind)}`,
  ];
  if (state.mode === "webcodecs") {
    lines.push(`${K("uplink")}${pair(win.up)}`, `${K("downlink")}${pair(win.down)}`, `${K("decode")}${pair(win.decode)}`);
    const r = s.relay;
    lines.push(`<span class="k">drops</span> relay ${r?.you?.dropped ?? 0} · skip ${s.decoderSkips} · discont ${s.disconts}`);
  }
  for (const [k, v] of active?.info?.() ?? []) lines.push(`${K(k)}${v}`);
  lines.push(state.measure
    ? `${K("glass2glass")}${pair(win.g2g)}  <span class="k">(${s.g2g.reads} reads)</span>`
    : `<span class="k">glass2glass   press M, then film stamp.html</span>`);
  if (state.mode === "webcodecs" || state.mode === "mse")
    lines.push(`<span class="k">objects</span> ${s.objects}${s.objectsAgeMs !== null ? ` (${fmt(s.objectsAgeMs, 0)} ms old)` : ""}`);
  const r = s.relay;
  if (r) lines.push(`<span class="k">relay</span> ${r.viewers} viewer(s) · ingest ${fmt(r.ingest?.fps)} fps · rtt ${fmt(s.rttMs, 2)} ms`);
  if (Math.abs(wallOffset) > 2) lines.push(`<span class="k">clock</span> relay ${wallOffset > 0 ? "+" : ""}${fmt(wallOffset, 0)} ms vs this machine`);
  hud.innerHTML = lines.filter(Boolean).join("\n");
}

// ------------------------------------------------------------------ controls
$("bar").addEventListener("click", (e) => {
  const b = e.target.closest("button");
  if (b) switchTo({ mode: b.dataset.mode });
});
$("bar").querySelector("select").addEventListener("change", (e) => switchTo({ stream: e.target.value }));
addEventListener("keydown", (e) => {
  if (e.target.tagName === "SELECT") return;
  const k = e.key.toLowerCase();
  if (k >= "1" && k <= "6") switchTo({ mode: MODES[+k - 1] });
  if (k === "s") state.showStats = !state.showStats;
  if (k === "o") { state.showObjects = !state.showObjects; drawObjects(); }
  if (k === "m") state.measure = !state.measure;
  if (k === "f") document.fullscreenElement ? document.exitFullscreen() : document.documentElement.requestFullscreen();
});

renderBar();
setInterval(renderHud, 250);
setInterval(refreshLists, 3000);
setInterval(syncWall, 30000);
refreshLists();
syncWall().finally(start);
