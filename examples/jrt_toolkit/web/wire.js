// =============================================================================
// web/wire.js   JRT1 framing + clock sync, browser side (see docs/JRT_PROTOCOL.md)
// =============================================================================

export const MAGIC = 0x4a525431;
export const HEADER = 40;
export const TYPE = { VIDEO: 1, META: 2, PING: 3, PONG: 4, HELLO: 5, STATS: 6, OBJECTS: 7, OPEN: 8, CMAF: 9 };
export const FLAG = { KEY: 1, CONFIG: 2, DISCONT: 4, CATCHUP: 8 };

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[i] = c >>> 0;
  }
  return t;
})();

export function crc32(u8) {
  let c = 0xffffffff;
  for (let i = 0; i < u8.length; i++) c = CRC_TABLE[(c ^ u8[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

// Parse one frame from an ArrayBuffer (one WebSocket message). null if invalid.
export function parseFrame(buf, verifyCrc = false) {
  if (buf.byteLength < HEADER) return null;
  const dv = new DataView(buf);
  if (dv.getUint32(0) !== MAGIC || dv.getUint8(4) !== 1) return null;
  const len = dv.getUint32(12);
  if (buf.byteLength < HEADER + len) return null;
  const f = {
    type: dv.getUint8(5),
    flags: dv.getUint16(6),
    seq: dv.getUint32(8),
    len,
    srcNs: Number(dv.getBigInt64(16)),
    relayNs: Number(dv.getBigInt64(24)),
    uplinkUs: dv.getInt32(32),
    crc: dv.getUint32(36),
    payload: new Uint8Array(buf, HEADER, len),
  };
  if (verifyCrc && crc32(f.payload) !== f.crc) return null;
  return f;
}

export function buildFrame(type, payload, seq = 0) {
  const buf = new ArrayBuffer(HEADER + payload.length);
  const dv = new DataView(buf);
  dv.setUint32(0, MAGIC);
  dv.setUint8(4, 1);
  dv.setUint8(5, type);
  dv.setUint16(6, 0);
  dv.setUint32(8, seq);
  dv.setUint32(12, payload.length);
  dv.setBigInt64(16, 0n);
  dv.setBigInt64(24, 0n);
  dv.setInt32(32, -1);
  dv.setUint32(36, crc32(payload));
  new Uint8Array(buf, HEADER).set(payload);
  return buf;
}

export function pingFrame(id, t1Ns) {
  const p = new Uint8Array(28);
  const dv = new DataView(p.buffer);
  dv.setUint32(0, id);
  dv.setBigInt64(4, BigInt(Math.round(t1Ns)));
  return buildFrame(TYPE.PING, p);
}

export function parsePing(payload) {
  if (payload.length < 28) return null;
  const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  return {
    id: dv.getUint32(0),
    t1: Number(dv.getBigInt64(4)),
    t2: Number(dv.getBigInt64(12)),
    t3: Number(dv.getBigInt64(20)),
  };
}

// "avc1.PPCCLL" from the first SPS (NAL type 7) in an Annex-B buffer.
export function codecFromAnnexB(u8) {
  for (let i = 0; i + 6 < u8.length; i++) {
    if (u8[i] === 0 && u8[i + 1] === 0 && u8[i + 2] === 1 && (u8[i + 3] & 0x1f) === 7) {
      const h = (b) => b.toString(16).padStart(2, "0").toUpperCase();
      return `avc1.${h(u8[i + 4])}${h(u8[i + 5])}${h(u8[i + 6])}`;
    }
  }
  return null;
}

// NTP-style offset (remote - local) from the minimum-delay sample of a window.
export class ClockSync {
  constructor(window = 16) {
    this.window = window;
    this.samples = [];
    this.offset = 0;
    this.rtt = 0;
  }
  add(t1, t2, t3, t4) {
    const delay = t4 - t1 - (t3 - t2);
    if (delay < 0) return;
    this.samples.push({ offset: (t2 - t1 + (t3 - t4)) / 2, delay });
    if (this.samples.length > this.window) this.samples.shift();
    const best = this.samples.reduce((a, b) => (b.delay < a.delay ? b : a));
    this.offset = best.offset;
    this.rtt = best.delay;
  }
  get valid() {
    return this.samples.length > 0;
  }
  toLocal(remote) {
    return remote - this.offset;
  }
}

// Exact nearest-rank percentiles over the most recent `cap` samples.
export class Window {
  constructor(cap = 300) {
    this.cap = cap;
    this.v = [];
  }
  add(x) {
    this.v.push(x);
    if (this.v.length > this.cap) this.v.shift();
  }
  pct(q) {
    if (!this.v.length) return NaN;
    const s = [...this.v].sort((a, b) => a - b);
    return s[Math.min(s.length - 1, Math.max(0, Math.ceil(q * s.length) - 1))];
  }
  get n() {
    return this.v.length;
  }
}
