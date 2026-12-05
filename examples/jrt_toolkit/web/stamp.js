// =============================================================================
// web/stamp.js   visual timestamp, browser side (mirror of include/jrt/stamp.hpp)
// =============================================================================
// Layout (48 equal cells, 1 = dark): [1 0 1 0][32-bit value MSB first]
// [CRC-8/SMBus of the value][0 1 0 1], with a light quiet zone of 2 cells.
// The value is wall-clock milliseconds modulo 2^32. The decoder is the same
// algorithm as the C++ one; web/test/run.mjs and tests/test_stamp.cpp pin both
// to the same golden pattern.
// =============================================================================

export const CELLS = 48;
export const QUIET = 2;
export const DARK = 16;
export const LIGHT = 235;

export function crc8(bytes) {
  let c = 0;
  for (const b of bytes) {
    c ^= b;
    for (let k = 0; k < 8; k++) c = c & 0x80 ? ((c << 1) ^ 0x07) & 0xff : (c << 1) & 0xff;
  }
  return c;
}

const be4 = (v) => [(v >>> 24) & 0xff, (v >>> 16) & 0xff, (v >>> 8) & 0xff, v & 0xff];

export function pattern(value) {
  value >>>= 0;
  const p = new Uint8Array(CELLS);
  p.set([1, 0, 1, 0], 0);
  for (let i = 0; i < 32; i++) p[4 + i] = (value >>> (31 - i)) & 1;
  const c = crc8(be4(value));
  for (let i = 0; i < 8; i++) p[36 + i] = (c >> (7 - i)) & 1;
  p.set([0, 1, 0, 1], 44);
  return p;
}

export const footprintW = (cell) => (CELLS + 2 * QUIET) * cell;
export const footprintH = (cell, barH) => barH + 2 * QUIET * cell;

// Draw on a 2D canvas context; (x, y) = top-left of the quiet zone.
export function drawStamp(ctx, x, y, cell, barH, value) {
  ctx.fillStyle = `rgb(${LIGHT},${LIGHT},${LIGHT})`;
  ctx.fillRect(x, y, footprintW(cell), footprintH(cell, barH));
  ctx.fillStyle = `rgb(${DARK},${DARK},${DARK})`;
  const bits = pattern(value);
  for (let k = 0; k < CELLS; k++) if (bits[k]) ctx.fillRect(x + (QUIET + k) * cell, y + QUIET * cell, cell, barH);
}

function readBits(row, width, x0, w, thr) {
  const bits = new Uint8Array(CELLS);
  for (let k = 0; k < CELLS; k++) {
    const c = x0 + (k + 0.5) * w;
    let a = Math.max(0, Math.min(width - 1, Math.floor(c - 0.25 * w)));
    let b = Math.max(a + 1, Math.min(width, Math.ceil(c + 0.25 * w)));
    let sum = 0;
    for (let x = a; x < b; x++) sum += row[x];
    bits[k] = sum < thr * (b - a) ? 1 : 0;
  }
  const start = [1, 0, 1, 0], stop = [0, 1, 0, 1];
  for (let i = 0; i < 4; i++) if (bits[i] !== start[i] || bits[CELLS - 4 + i] !== stop[i]) return null;
  let v = 0;
  for (let i = 0; i < 32; i++) v = ((v << 1) | bits[4 + i]) >>> 0;
  let crc = 0;
  for (let i = 0; i < 8; i++) crc = (crc << 1) | bits[36 + i];
  return crc8(be4(v)) === crc ? v : null;
}

// row: luma values (Uint8Array or array). Returns the value or null.
export function decodeRow(row, width) {
  if (width < CELLS * 2) return null;
  let lo = 255, hi = 0;
  for (let x = 0; x < width; x++) {
    if (row[x] < lo) lo = row[x];
    if (row[x] > hi) hi = row[x];
  }
  if (hi - lo < 40) return null;
  const thr = (lo + hi) >> 1;
  const runs = [];
  let cur = row[0] < thr, start = 0;
  for (let x = 1; x <= width; x++) {
    const d = x < width ? row[x] < thr : !cur;
    if (d !== cur) {
      runs.push({ dark: cur, start, len: x - start });
      cur = d;
      start = x;
    }
  }
  for (let i = 1; i + 3 < runs.length; i++) {
    const r0 = runs[i], r1 = runs[i + 1], r2 = runs[i + 2], r3 = runs[i + 3];
    if (!(r0.dark && !r1.dark && r2.dark && !r3.dark)) continue;
    const w = (r0.len + r1.len + r2.len) / 3;
    if (w < 1.5) continue;
    if ([r0, r1, r2].some((r) => r.len < 0.5 * w || r.len > 1.5 * w) || r3.len < 0.5 * w) continue;
    if (runs[i - 1].dark || runs[i - 1].len < w) continue;
    const x0 = r0.start, expectEnd = x0 + CELLS * w;
    const cands = [];
    for (let j = i + 4; j < runs.length; j++) {
      const q = runs[j], end = q.start + q.len;
      if (end > expectEnd + 4 * w) break;
      if (!q.dark || q.len < 0.5 * w || q.len > 1.5 * w || Math.abs(end - expectEnd) > 4 * w) continue;
      if (j + 1 >= runs.length || runs[j + 1].len >= w) cands.push([Math.abs(end - expectEnd), end]);
    }
    cands.sort((a, b) => a[0] - b[0]);
    for (const [, end] of cands) {
      const v = readBits(row, width, x0, (end - x0) / CELLS, thr);
      if (v !== null) return v;
    }
  }
  return null;
}

function vote(values, minVotes) {
  const votes = new Map();
  let best = 0, val = null;
  for (const v of values) {
    const n = (votes.get(v) || 0) + 1;
    votes.set(v, n);
    if (n > best) [best, val] = [n, v];
  }
  return best >= minVotes ? val : null;
}

export function decodeLuma(luma, stride, width, height, rowStep = 2, minVotes = 2) {
  const found = [];
  for (let y = 0; y < height; y += Math.max(1, rowStep)) {
    const v = decodeRow(luma.subarray(y * stride, y * stride + width), width);
    if (v !== null) found.push(v);
  }
  return vote(found, minVotes);
}

// ImageData (RGBA) straight from a canvas; luma is computed only for scanned rows.
export function decodeImageData(img, rowStep = 2, minVotes = 2) {
  const { width, height, data } = img;
  const row = new Uint8Array(width);
  const found = [];
  for (let y = 0; y < height; y += Math.max(1, rowStep)) {
    let o = y * width * 4;
    for (let x = 0; x < width; x++, o += 4) row[x] = (data[o] * 77 + data[o + 1] * 150 + data[o + 2] * 29) >> 8;
    const v = decodeRow(row, width);
    if (v !== null) found.push(v);
  }
  return vote(found, minVotes);
}

export const nowWallMs = () => performance.timeOrigin + performance.now();
// Signed (now - stamp) in ms across the 2^32 wrap.
export const ageMs = (nowMs, stamp) => ((Math.floor(nowMs) >>> 0) - stamp) | 0;
