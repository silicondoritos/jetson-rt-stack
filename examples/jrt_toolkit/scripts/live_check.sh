#!/usr/bin/env bash
# =============================================================================
# scripts/live_check.sh BUILD_DIR   multi-stream relay outputs (CTest: live)
# =============================================================================
# Two cameras (cam1, cam2) publish into one relay with a token and recording
# on. Asserts, with real clients:
#   - the token gates HTTP (403 without it, 200 with ?t=)
#   - /api/streams lists both streams with their codec
#   - LL-HLS: the playlist has parts and a preload hint; a blocking reload for
#     the hinted part returns once it exists; the hinted part itself is served
#   - ffmpeg plays the live LL-HLS playlist without a decode error
#   - the DASH MPD is dynamic, with a SegmentTimeline
#   - a JRT1 subscriber on --stream cam2 receives frames with no gaps
#   - after the relay restarts, the recordings are found again by rescanning
#     the directory, and the VOD playlist decodes in full
# Exit 77 (= skipped) without ffmpeg/ffprobe with libx264, or without curl.
# Ports 18xxx/16xxx so it does not collide with a running relay or e2e_check.
# =============================================================================
set -u
B=${1:?usage: live_check.sh BUILD_DIR}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v ffmpeg >/dev/null || ! command -v ffprobe >/dev/null || ! command -v curl >/dev/null ||
   ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx264; then
  echo "SKIP: ffmpeg/ffprobe with libx264, or curl, not found"; exit 77
fi
T=$(mktemp -d); PIDS=(); RELAY=
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"} $RELAY; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$T"/*.log; do echo "--- $f"; tail -5 "$f"; done; exit 1; }
ok() { echo "  ok   $*"; }
TOK=s3cret
H=http://127.0.0.1:18080
relay() {
  "$B/jrt-relay" --ingest 127.0.0.1:18000 --sub 127.0.0.1:18001 --http 127.0.0.1:18080 --web "$ROOT/web" \
    --token $TOK --record "$T/rec" --log-every 60 >>"$T/relay.log" 2>&1 & RELAY=$!
  for _ in $(seq 50); do curl -s -o /dev/null "$H/time" && return; sleep 0.1; done
  fail "relay did not start"
}
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }

relay
for i in 1 2; do
  "$B/jrt-push" --in "rtp://127.0.0.1:1670$i" --relay 127.0.0.1:18000 --stream "cam$i" --token $TOK \
    --stats-every 60 >"$T/push$i.log" 2>&1 & PIDS+=($!)
  ( "$B/jrt-synth" --size 640x360 --fps 30 --secs 10 2>/dev/null |
    ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s 640x360 -r 30 -i - \
      -c:v libx264 -preset ultrafast -tune zerolatency -g 15 -bf 0 -b:v 1M -x264-params repeat-headers=1 \
      -f rtp -pkt_size 1200 -sdp_file /dev/null "rtp://127.0.0.1:1670$i" >"$T/ffmpeg$i.log" 2>&1 ) & PIDS+=($!)
done
"$B/jrt-sub" --relay 127.0.0.1:18001 --stream cam2 --token $TOK --secs 6 --json "$T/sub.json" \
  >"$T/sub.log" 2>&1 & SUB=$!
sleep 3.5

[ "$(code "$H/live/cam1/index.m3u8")" = 403 ] || fail "playlist served without a token"
[ "$(code "$H/live/cam1/index.m3u8?t=$TOK")" = 200 ] || fail "playlist refused with the token"
ok "token: 403 without, 200 with"

curl -s "$H/api/streams?t=$TOK" >"$T/streams.json"
python3 - "$T/streams.json" <<'EOF' || fail "/api/streams"
import json, sys
s = json.load(open(sys.argv[1]))
names = {x["name"]: x for x in s["streams"]}
assert {"cam1", "cam2"} <= names.keys(), names.keys()
assert all(names[n]["codec"].startswith("avc1.") for n in ("cam1", "cam2"))
print("  ok   /api/streams: cam1, cam2 live,", names["cam1"]["codec"])
EOF

curl -s "$H/live/cam1/index.m3u8?t=$TOK" >"$T/pl.m3u8"
grep -q '^#EXT-X-PART:' "$T/pl.m3u8" && grep -q '^#EXT-X-PRELOAD-HINT:' "$T/pl.m3u8" &&
  grep -q 'CAN-BLOCK-RELOAD=YES' "$T/pl.m3u8" || fail "LL-HLS tags missing"
read -r MSN PART < <(sed -nE 's/.*PRELOAD-HINT.*part-([0-9]+)\.([0-9]+)\.m4s.*/\1 \2/p' "$T/pl.m3u8")
t=$(curl -s -o "$T/pl2.m3u8" -w '%{time_total}' "$H/live/cam1/index.m3u8?t=$TOK&_HLS_msn=$MSN&_HLS_part=$PART")
grep -q "part-$MSN.$PART.m4s\"" "$T/pl2.m3u8" || fail "blocking reload did not contain part $MSN.$PART"
ok "blocking reload for part $MSN.$PART returned in ${t}s with it listed"
HINT=$(sed -nE 's/.*PRELOAD-HINT:TYPE=PART,URI="([^"]+)".*/\1/p' "$T/pl2.m3u8")
n=$(curl -s -o "$T/part.m4s" -w '%{http_code} %{size_download} %{time_total}' "$H/live/cam1/$HINT?t=$TOK")
read -r c sz t <<<"$n"
[ "$c" = 200 ] && [ "$sz" -gt 0 ] || fail "preload-hinted $HINT got '$n'"
ok "preload hint $HINT: request parked until produced, ${sz} bytes in ${t}s"

# ffmpeg keeps the token on every request through the cookie. -enc_time_base -1 keeps
# the stream's 90 kHz clock: by default ffmpeg rounds to 1/30 s, and two frames the
# packager shortened slightly (to stay in step with a source that ran late) can land
# on the same tick, which it reports as non-monotonic dts although nothing is wrong.
ffmpeg -hide_banner -loglevel error -cookies "jrt_t=$TOK; path=/;" -i "$H/live/cam2/index.m3u8" -t 3 \
  -enc_time_base:v -1 -f null - \
  >"$T/play.log" 2>&1 || fail "ffmpeg could not play the live playlist"
[ ! -s "$T/play.log" ] || fail "decode errors playing LL-HLS"
ok "ffmpeg plays live LL-HLS (cam2) with no errors"

curl -s "$H/live/cam1/manifest.mpd?t=$TOK" >"$T/m.mpd"
grep -q 'type="dynamic"' "$T/m.mpd" && grep -q '<S t=' "$T/m.mpd" && grep -q 'UTCTiming' "$T/m.mpd" ||
  fail "MPD"
ok "DASH: dynamic MPD with SegmentTimeline and UTCTiming"

wait $SUB || fail "jrt-sub exited non-zero"
python3 - "$T/sub.json" <<'EOF' || fail "jrt-sub metrics"
import json, sys
s = json.load(open(sys.argv[1]))
ok = s["frames"] >= 120 and s["seq_gaps"] == 0
print(("  ok   " if ok else "  FAIL ") + "JRT1 subscriber on cam2: %d frames, %d gaps" % (s["frames"], s["seq_gaps"]))
sys.exit(0 if ok else 1)
EOF

# Wait for the encoders to finish, then let the final segments land on disk.
for p in "${PIDS[@]}"; do pgrep -P "$p" -f jrt-synth >/dev/null && wait "$p" 2>/dev/null; done
sleep 4
kill $RELAY; wait $RELAY 2>/dev/null
relay
curl -s "$H/api/recordings?t=$TOK" >"$T/rec.json"
python3 - "$T/rec.json" <<'EOF' || fail "/api/recordings after restart"
import json, sys
r = json.load(open(sys.argv[1]))
assert r["segments"] >= 12 and {"cam1", "cam2"} <= r["streams"].keys(), r
span = r["streams"]["cam1"][0]
print("  ok   after restart: %d segments rescanned, cam1 spans %.1f s" % (r["segments"], (span[1] - span[0]) / 1000))
EOF
got=$(ffprobe -v error -cookies "jrt_t=$TOK; path=/;" -count_frames -show_entries stream=width,height,nb_read_frames \
      -of csv=p=0 "$H/rec/cam1/index.m3u8" 2>"$T/vod.log" | head -1)
frames=${got##*,}
[ "${got%,*}" = "640,360" ] && [ "${frames:-0}" -ge 200 ] && [ ! -s "$T/vod.log" ] || fail "VOD playback: '$got'"
ok "recorded VOD playlist decodes: $frames frames, 640x360"
echo PASS
