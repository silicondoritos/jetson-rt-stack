#!/usr/bin/env bash
# =============================================================================
# scripts/scale_bench.sh [BUILD_DIR]   one relay, many cameras, many viewers
# =============================================================================
# Encodes a test clip once (jrt-synth -> libx264), then jrt-load replays it as
# STREAMS publishers with VIEWERS JRT1 viewers each, against a relay that is
# also packaging every stream for LL-HLS/DASH (always on) and, with RECORD=1,
# writing every stream to disk. While it runs, the relay's CPU (% of one core)
# and resident memory are sampled every second.
#
#   STREAMS=80 VIEWERS=2 SECS=30 SIZE=1280x720 BITRATE=2M RECORD=1 scripts/scale_bench.sh
#
# Prints one line per second from jrt-load, then a summary; JSON goes to
# $OUT (default ./scale_bench.json). Fails unless every camera connected and
# every viewer received at least 95% of the frames with no sequence gaps.
# CTest "scale" runs a small configuration (32 x 2, 6 s).
# =============================================================================
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B=${1:-$ROOT/build}
STREAMS=${STREAMS:-80}; VIEWERS=${VIEWERS:-2}; SECS=${SECS:-30}
SIZE=${SIZE:-1280x720}; FPS=${FPS:-30}; BITRATE=${BITRATE:-2M}; GOP=${GOP:-30}
RECORD=${RECORD:-1}; OUT=${OUT:-$PWD/scale_bench.json}
command -v ffmpeg >/dev/null || { echo "needs ffmpeg with libx264"; exit 77; }
ulimit -n 8192 2>/dev/null || ulimit -n "$(ulimit -Hn)"
T=$(mktemp -d); RELAY=
trap '[ -n "$RELAY" ] && kill $RELAY 2>/dev/null; wait 2>/dev/null; rm -rf "$T"' EXIT

echo "encoding a ${SIZE} ${FPS} fps ${BITRATE} clip (GOP ${GOP})..."
"$B/jrt-synth" --size "$SIZE" --fps "$FPS" --secs 10 2>/dev/null |
  ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
    -c:v libx264 -preset veryfast -tune zerolatency -g "$GOP" -bf 0 -b:v "$BITRATE" -maxrate "$BITRATE" \
    -bufsize "$BITRATE" -x264-params repeat-headers=1 -f h264 "$T/clip.h264" || exit 1

REC=(); [ "$RECORD" = 1 ] && REC=(--record "$T/rec" --record-gb 4)
"$B/jrt-relay" --ingest 127.0.0.1:19000 --sub 127.0.0.1:19001 --http 127.0.0.1:19080 \
  --max-streams $((STREAMS + 8)) --max-subs $((STREAMS * VIEWERS + 64)) --log-every 10 ${REC[@]+"${REC[@]}"} \
  >"$T/relay.log" 2>&1 & RELAY=$!
sleep 0.3

( while kill -0 $RELAY 2>/dev/null; do ps -o %cpu=,rss= -p $RELAY; sleep 1; done ) >"$T/ps.log" 2>/dev/null &
"$B/jrt-load" --in "$T/clip.h264" --relay 127.0.0.1:19000 --sub 127.0.0.1:19001 --streams "$STREAMS" \
  --subs-per-stream "$VIEWERS" --fps "$FPS" --secs "$SECS" --ramp-ms 2000 --prefix cam --json "$OUT" & LOAD=$!
sleep $((SECS > 3 ? SECS - 2 : 1))  # while every camera is still publishing
curl -s http://127.0.0.1:19080/api/streams >"$T/streams.json"
[ "$RECORD" = 1 ] && curl -s http://127.0.0.1:19080/api/recordings >"$T/rec.json"
wait $LOAD; rc=$?
kill $RELAY; wait $RELAY 2>/dev/null; RELAY=

python3 - "$OUT" "$T/ps.log" "$T/streams.json" "$T/rec.json" "$STREAMS" "$VIEWERS" "$SIZE" "$BITRATE" <<'EOF'
import json, sys, os
out, ps, streams, rec, n, k, size, br = sys.argv[1:]
r = json.load(open(out))
rows = [l.split() for l in open(ps) if len(l.split()) == 2]
rows = rows[3:] if len(rows) > 6 else rows  # skip the connect ramp
cpu = sorted(float(c) for c, _ in rows) or [0]
rss = max((int(m) for _, m in rows), default=0) / 1024
s = [x for x in (json.load(open(streams))["streams"] if os.path.getsize(streams) else []) if x["name"].startswith("cam")]
live = [x for x in s if x.get("live")]
parts = sum(x.get("parts", 0) for x in s)
e = r["e2e_ms"]
print()
print(f"  {n} cameras ({size} @ {br}) x {k} viewers through one relay, {r['secs']:.0f} s")
print(f"  relay CPU        median {cpu[len(cpu)//2]:.0f}%  max {cpu[-1]:.0f}% of one core   RSS max {rss:.0f} MB")
kbps = sum(x.get("kbps", 0) for x in live)
print(f"  ingest           {r['steady_fps_sent']:.0f} frames/s, {kbps/1000:.0f} Mbit/s from {r['publishers_up']} publishers ({len(live)} live in /api/streams)")
print(f"  delivered        {r['steady_fps_received']:.0f} frames/s to {r['subscribers_up']} viewers, {r['seq_gaps']} gaps, {r['publisher_drops']} publisher drops")
print(f"  end-to-end       p50 {e['p50']:.2f}  p95 {e['p95']:.2f}  p99 {e['p99']:.2f}  max {e['max']:.2f} ms")
print(f"  LL-HLS/DASH      {parts} parts packaged across {len(s)} streams")
if os.path.exists(rec) and os.path.getsize(rec):
    q = json.load(open(rec))
    print(f"  recording        {q['segments']} segments, {q['bytes']/1e6:.0f} MB, write max {q['max_write_ms']:.1f} ms, dropped {q['dropped']}")
r.update(relay_cpu_median=cpu[len(cpu)//2], relay_cpu_max=cpu[-1], relay_rss_mb=rss, parts=parts)
json.dump(r, open(out, "w"))
want = int(n) * int(k) * float(r["fps"])
ok = r["seq_gaps"] == 0 and r["publishers_up"] == int(n) and r["steady_fps_received"] >= 0.95 * want
print("  PASS" if ok else f"  FAIL: want {want:.0f} frames/s delivered with no gaps")
sys.exit(0 if ok else 1)
EOF
prc=$?
exit $((rc || prc))
