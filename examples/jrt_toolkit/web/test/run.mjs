// node web/test/run.mjs   tests for the browser modules (no dependencies)
import assert from "node:assert/strict";
import { pattern, crc8, decodeRow, decodeLuma, CELLS, QUIET, DARK, LIGHT, ageMs } from "../stamp.js";
import { crc32, buildFrame, parseFrame, pingFrame, parsePing, codecFromAnnexB, ClockSync, Window, TYPE, MAGIC } from "../wire.js";

let failed = 0, passed = 0;
function test(name, fn) {
  try {
    fn();
    passed++;
    console.log(`  ok   ${name}`);
  } catch (e) {
    failed++;
    console.log(`  FAIL ${name}\n       ${e.message}`);
  }
}

const enc = (s) => new TextEncoder().encode(s);

function drawLuma(img, W, H, x, y, cell, barH, value) {
  const fw = (CELLS + 2 * QUIET) * cell, fh = barH + 2 * QUIET * cell;
  for (let yy = y; yy < Math.min(H, y + fh); yy++) for (let xx = x; xx < Math.min(W, x + fw); xx++) img[yy * W + xx] = LIGHT;
  const bits = pattern(value);
  for (let k = 0; k < CELLS; k++) {
    if (!bits[k]) continue;
    for (let yy = y + QUIET * cell; yy < y + QUIET * cell + barH; yy++)
      for (let xx = x + (QUIET + k) * cell; xx < x + (QUIET + k + 1) * cell; xx++) img[yy * W + xx] = DARK;
  }
}

test("crc8 / crc32 check values", () => {
  assert.equal(crc8(enc("123456789")), 0xf4);
  assert.equal(crc32(enc("123456789")), 0xcbf43926);
});

test("stamp golden pattern matches C++ (tests/test_stamp.cpp)", () => {
  assert.equal([...pattern(0xdeadbeef)].join(""), "101011011110101011011011111011101111110010100101");
});

test("stamp roundtrip on busy luma, many cell sizes and values", () => {
  for (const cell of [3, 4, 6, 9]) {
    for (const v of [0, 1, 0xffffffff, 0x5a5ac3c3, 1733372400]) {
      const W = 900, H = 120;
      const img = new Uint8Array(W * H);
      for (let i = 0; i < img.length; i++) img[i] = (i * 7 + ((i / W) | 0) * 13) & 0xff;
      drawLuma(img, W, H, 11, 10, cell, 4 * cell, v);
      assert.equal(decodeLuma(img, W, W, H), v >>> 0, `cell ${cell} value ${v}`);
    }
  }
});

test("stamp rejects a flipped cell", () => {
  const W = 800, H = 60, cell = 6;
  const img = new Uint8Array(W * H).fill(128);
  drawLuma(img, W, H, 4, 4, cell, 20, 0x12345678);
  const x0 = 4 + (QUIET + 9) * cell;
  for (let y = 0; y < H; y++) for (let x = x0; x < x0 + cell; x++) img[y * W + x] = 251 - img[y * W + x];
  assert.equal(decodeLuma(img, W, W, H), null);
  assert.equal(decodeRow(new Uint8Array(W).fill(100), W), null);
});

test("stamp age wraps at 2^32", () => {
  assert.equal(ageMs(1000, 900), 100);
  assert.equal(ageMs(2 ** 32 + 5, 0xfffffffb), 10);
});

test("wire frame build/parse + crc", () => {
  const buf = buildFrame(TYPE.META, enc('{"codec":"avc1.42C01F"}'), 7);
  const dv = new DataView(buf);
  assert.equal(dv.getUint32(0), MAGIC);
  const f = parseFrame(buf, true);
  assert.ok(f);
  assert.equal(f.type, TYPE.META);
  assert.equal(f.seq, 7);
  assert.equal(new TextDecoder().decode(f.payload), '{"codec":"avc1.42C01F"}');
  new Uint8Array(buf)[45] ^= 1;
  assert.equal(parseFrame(buf, true), null);
  assert.equal(parseFrame(new ArrayBuffer(10)), null);
});

test("ping roundtrip", () => {
  const f = parseFrame(pingFrame(42, 123456789012), true);
  assert.equal(f.type, TYPE.PING);
  const p = parsePing(f.payload);
  assert.equal(p.id, 42);
  assert.equal(p.t1, 123456789012);
});

test("codec string from Annex-B SPS", () => {
  const au = new Uint8Array([0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xac, 0, 0, 0, 1, 0x65, 0x88]);
  assert.equal(codecFromAnnexB(au), "avc1.640028");
  assert.equal(codecFromAnnexB(new Uint8Array([0, 0, 1, 0x41, 1, 2, 3, 4])), null);
});

test("clock sync picks the least-queued exchange", () => {
  const cs = new ClockSync();
  const off = 5e9;
  for (let i = 0; i < 20; i++) {
    const up = 2e6 + (i % 5 ? 7e6 : 0), down = 2e6 + (i % 5 ? 1e6 : 0);
    const t1 = i * 5e8, t2 = t1 + up + off, t3 = t2 + 1e5, t4 = t3 - off + down;
    cs.add(t1, t2, t3, t4);
  }
  assert.ok(Math.abs(cs.offset - off) < 1);
  assert.ok(Math.abs(cs.rtt - 4e6) < 1);
});

test("window percentiles", () => {
  const w = new Window(1000);
  for (let i = 1; i <= 100; i++) w.add(i);
  assert.equal(w.pct(0.5), 50);
  assert.equal(w.pct(0.95), 95);
});

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
