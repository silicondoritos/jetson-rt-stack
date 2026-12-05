#!/usr/bin/env bash
# =============================================================================
# scripts/e2e_check.sh BUILD_DIR   end-to-end loopback check (CTest: e2e-loopback)
# =============================================================================
# jrt-synth -> ffmpeg libx264 -> RTP -> jrt-push -> jrt-relay -> jrt-sub, plus
# the vision side-channel (synth detections -> jrt-track -> push --objects).
# Asserts: frames flow at rate, no sequence gaps, zero discontinuities, the
# received H.264 decodes without errors, the visual timestamp survives the
# codec, and object messages reach the subscriber.
# Exit 77 (= skipped) when ffmpeg with libx264 is not available.
# Uses ports 17xxx/15xxx so it does not collide with a running relay.
# =============================================================================
set -u
B=${1:?usage: e2e_check.sh BUILD_DIR}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v ffmpeg >/dev/null || ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx264; then
  echo "SKIP: ffmpeg with libx264 not found"; exit 77
fi
T=$(mktemp -d); PIDS=()
cleanup() { for p in "${PIDS[@]}"; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$T"/*.log; do echo "--- $f"; tail -5 "$f"; done; exit 1; }

"$B/jrt-relay" --ingest 127.0.0.1:17000 --sub 127.0.0.1:17001 --http off --log-every 60 >"$T/relay.log" 2>&1 & PIDS+=($!)
sleep 0.3
"$B/jrt-push" --in rtp://127.0.0.1:15600 --relay 127.0.0.1:17000 --objects udp://127.0.0.1:15601 --stats-every 60 >"$T/push.log" 2>&1 & PIDS+=($!)
"$B/jrt-track" --in udp://127.0.0.1:15602 --out udp://127.0.0.1:15601 --labels "$ROOT/data/coco80.txt" >"$T/track.log" 2>&1 & PIDS+=($!)
sleep 0.3
( "$B/jrt-synth" --size 640x360 --fps 30 --secs 9 --dets udp://127.0.0.1:15602 2>"$T/synth.log" |
  ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s 640x360 -r 30 -i - \
    -c:v libx264 -preset ultrafast -tune zerolatency -g 15 -bf 0 -b:v 2M -x264-params repeat-headers=1 \
    -f rtp -pkt_size 1200 -sdp_file "$T/s.sdp" rtp://127.0.0.1:15600 >"$T/ffmpeg.log" 2>&1 ) & PIDS+=($!)
sleep 1.5
"$B/jrt-sub" --relay 127.0.0.1:17001 --secs 5 --json "$T/sub.json" --out "$T/out.h264" >"$T/sub.log" 2>&1 || fail "jrt-sub exited non-zero"

python3 - "$T/sub.json" <<'EOF' || fail "metrics"
import json, sys
s = json.load(open(sys.argv[1]))
checks = {
    "frames >= 120 in 5 s": s["frames"] >= 120,
    "no sequence gaps": s["seq_gaps"] == 0,
    "no discontinuities": s["discontinuities"] == 0,
    "uplink measured": s["uplink_ms"]["n"] > 0 and s["uplink_unknown"] < 60,
    "object messages received": s["objects_msgs"] > 60,
}
for k, ok in checks.items():
    print(("  ok   " if ok else "  FAIL ") + k)
print("  total_ms p50 %.2f p95 %.2f" % (s["total_ms"]["p50"], s["total_ms"]["p95"]))
sys.exit(0 if all(checks.values()) else 1)
EOF
errs=$(ffmpeg -hide_banner -loglevel error -i "$T/out.h264" -f null - 2>&1 | wc -l)
[ "$errs" -eq 0 ] || fail "received stream has $errs decode errors"
echo "  ok   received H.264 decodes cleanly"
ffmpeg -hide_banner -loglevel error -i "$T/out.h264" -f rawvideo -pix_fmt gray - 2>/dev/null |
  "$B/jrt-stampread" --size 640x360 --skip 0 --json "$T/stamp.json" >/dev/null 2>&1
python3 -c "
import json,sys; s=json.load(open('$T/stamp.json'))
ok = s['frames'] > 0 and s['decoded'] / s['frames'] > 0.98
print(('  ok   ' if ok else '  FAIL ') + 'visual timestamp decoded in %d/%d frames' % (s['decoded'], s['frames']))
sys.exit(0 if ok else 1)" || fail "stamp"
echo "PASS"
