#!/usr/bin/env bash
# =============================================================================
# scripts/rtsp_check.sh BUILD_DIR   RTSP camera ingest (CTest: rtsp)
# =============================================================================
# A stand-in camera (scripts/rtsp_test_camera.py: Digest auth, SPS/PPS only in
# the SDP, media before the PLAY response, a 4 s session timeout, and one stall)
# is pulled by `jrt-push --in rtsp://` into a relay. Asserts:
#   - the session comes up through the Digest challenge and video flows
#   - the SDP's parameter sets make the stream decodable (ffmpeg decodes the
#     relay's LL-HLS; the camera sends no SPS/PPS in-band)
#   - the session is kept alive (GET_PARAMETER before the timeout, never EXPIRED)
#   - when the camera stops sending but keeps the socket open, the watchdog
#     reconnects and video resumes in a second session
#   - a wrong password is reported as such, without the password in the log
# Exit 77 (= skipped) without ffmpeg/ffprobe with libx264, curl or python3.
# =============================================================================
set -u
B=${1:?usage: rtsp_check.sh BUILD_DIR}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v ffmpeg >/dev/null || ! command -v ffprobe >/dev/null || ! command -v curl >/dev/null ||
   ! command -v python3 >/dev/null || ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx264; then
  echo "SKIP: ffmpeg/ffprobe with libx264, curl or python3 not found"; exit 77
fi
T=$(mktemp -d); PIDS=()
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"}; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$T"/*.log; do echo "--- $f"; tail -8 "$f"; done; exit 1; }
ok() { echo "  ok   $*"; }
H=http://127.0.0.1:19080

"$B/jrt-relay" --ingest 127.0.0.1:19000 --sub 127.0.0.1:19001 --http 127.0.0.1:19080 --web "$ROOT/web" \
  --log-every 60 >"$T/relay.log" 2>&1 & PIDS+=($!)
( "$B/jrt-synth" --size 640x360 --fps 30 --secs 22 2>/dev/null |
  ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s 640x360 -r 30 -i - \
    -c:v libx264 -preset ultrafast -tune zerolatency -g 15 -bf 0 -b:v 1M -flags +global_header \
    -f rtp -pkt_size 1200 -sdp_file "$T/cam.sdp" "rtp://127.0.0.1:19700" >"$T/ffmpeg.log" 2>&1 ) & PIDS+=($!)
python3 "$ROOT/scripts/rtsp_test_camera.py" --port 19554 --rtp-port 19700 --sdp "$T/cam.sdp" --user admin \
  --password 's3cr@t' --strip-params --stall-after 5 --timeout 4 >"$T/camera.log" 2>&1 & PIDS+=($!)
for _ in $(seq 100); do grep -q READY "$T/camera.log" 2>/dev/null && break; sleep 0.1; done
grep -q READY "$T/camera.log" || fail "the test camera did not start"
grep -q sprop-parameter-sets "$T/cam.sdp" || fail "ffmpeg wrote no sprop-parameter-sets"

"$B/jrt-push" --in 'rtsp://admin:s3cr@t@127.0.0.1:19554/cam' --relay 127.0.0.1:19000 --stream cam1 \
  --stall-s 2 --stats-every 60 >"$T/push.log" 2>&1 & PIDS+=($!)

for _ in $(seq 60); do grep -q "playing" "$T/push.log" && break; sleep 0.1; done
grep -q "playing, payload type 96" "$T/push.log" || fail "the session never reached PLAY"
grep -Eq "[1-9][0-9]* bytes of parameter sets" "$T/push.log" || fail "no parameter sets taken from the SDP"
ok "session up through the Digest challenge; SPS/PPS taken from the SDP"
grep -q 's3cr' "$T/push.log" && fail "the password appears in the log"

sleep 3
ffmpeg -hide_banner -v error -i "$H/live/cam1/index.m3u8" -frames:v 20 -enc_time_base:v -1 -f null - >"$T/decode.log" 2>&1 ||
  fail "ffmpeg could not decode the relay's HLS (the camera sends no SPS/PPS in-band)"
[ -s "$T/decode.log" ] && fail "decode errors: $(head -2 "$T/decode.log")"
ok "decodable with parameter sets only in the SDP: ffmpeg decoded 20 frames of the relay's LL-HLS cleanly"
grep -q "KEEPALIVE GET_PARAMETER" "$T/camera.log" || fail "no keep-alive within the 4 s session timeout"
grep -q EXPIRED "$T/camera.log" && fail "the session expired on the camera"
ok "kept alive with GET_PARAMETER inside the 4 s timeout"

# The camera stalls 5 s into session 1; the watchdog (2 s) reconnects.
for _ in $(seq 100); do grep -q "SESSION 2" "$T/camera.log" && break; sleep 0.1; done
grep -q STALL "$T/camera.log" || fail "the camera never stalled (test setup)"
grep -q "no video for 2 s" "$T/push.log" || fail "the stall was not detected"
grep -q "SESSION 2" "$T/camera.log" || fail "no second session after the stall"
F1=$(curl -s "$H/api/streams" | python3 -c 'import json,sys; print(json.load(sys.stdin)["streams"][0]["frames"])')
sleep 2
F2=$(curl -s "$H/api/streams" | python3 -c 'import json,sys; print(json.load(sys.stdin)["streams"][0]["frames"])')
[ "$F2" -gt "$((F1 + 30))" ] || fail "video did not resume after the reconnect ($F1 -> $F2 frames)"
ok "stall detected after 2 s, reconnected, video resumed ($F1 -> $F2 frames in 2 s)"

"$B/jrt-push" --in 'rtsp://admin:wrongpw@127.0.0.1:19554/cam' --relay 127.0.0.1:19000 --stream cam2 \
  --stats-every 60 >"$T/push2.log" 2>&1 & P2=$!
sleep 1.5; kill $P2 2>/dev/null
grep -q "refused the user or password" "$T/push2.log" || fail "a wrong password was not explained"
grep -q wrongpw "$T/push2.log" && fail "the wrong password appears in the log"
ok "wrong password: explained, and not logged"
echo "PASS"
