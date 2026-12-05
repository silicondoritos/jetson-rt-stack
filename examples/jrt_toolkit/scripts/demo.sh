#!/usr/bin/env bash
# =============================================================================
# scripts/demo.sh   the whole pipeline on one machine, no camera, no Jetson
# =============================================================================
# jrt-synth (camera + fake detector) -> ffmpeg libx264 -> RTP -> jrt-push
#   -> jrt-relay -> browser at http://localhost:8080/?measure
# and synth detections -> jrt-track -> jrt-push --objects -> overlay.
#   CAMERAS=N   publish N streams: "live" (with objects) plus cam02..camNN
#   RECORD=DIR  record every stream (viewer key 5, /api/recordings)
#   RELAY_ARGS  extra jrt-relay flags, e.g. "--webrtc-drop 5" to watch WebRTC repair 5 % loss
# Ctrl-C stops everything.
# =============================================================================
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B=${BIN:-$ROOT/build}
SIZE=${SIZE:-1280x720}; FPS=${FPS:-30}; BITRATE=${BITRATE:-4M}; HTTP=${HTTP:-0.0.0.0:8080}
CAMERAS=${CAMERAS:-1}; RECORD=${RECORD:-}
command -v ffmpeg >/dev/null || { echo "needs ffmpeg with libx264"; exit 1; }
[ -x "$B/jrt-relay" ] || { echo "build first: make build"; exit 1; }
PIDS=()
trap 'for p in "${PIDS[@]}"; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null' EXIT INT TERM
# shellcheck disable=SC2086  # RELAY_ARGS is a list of flags
"$B/jrt-relay" --http "$HTTP" --web "$ROOT/web" ${RECORD:+--record "$RECORD"} ${RELAY_ARGS:-} & PIDS+=($!)
sleep 0.3
"$B/jrt-push" --in rtp://127.0.0.1:5600 --objects udp://127.0.0.1:5601 & PIDS+=($!)
"$B/jrt-track" --labels "$ROOT/data/coco80.txt" & PIDS+=($!)
sleep 0.3
( "$B/jrt-synth" --size "$SIZE" --fps "$FPS" --dets udp://127.0.0.1:5602 |
  ffmpeg -hide_banner -loglevel warning -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
    -c:v libx264 -preset ultrafast -tune zerolatency -g $((FPS / 2)) -bf 0 -b:v "$BITRATE" \
    -x264-params repeat-headers=1 -f rtp -pkt_size 1200 -sdp_file /dev/null rtp://127.0.0.1:5600 ) & PIDS+=($!)
for ((i = 2; i <= CAMERAS; i++)); do  # not seq: BSD seq counts down from 2 to 1
  name=$(printf 'cam%02d' "$i"); port=$((5700 + 2 * i))
  "$B/jrt-push" --in "rtp://127.0.0.1:$port" --stream "$name" --stats-every 60 & PIDS+=($!)
  ( "$B/jrt-synth" --size "$SIZE" --fps "$FPS" 2>/dev/null |
    ffmpeg -hide_banner -loglevel warning -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
      -c:v libx264 -preset ultrafast -tune zerolatency -g $((FPS / 2)) -bf 0 -b:v "$BITRATE" \
      -x264-params repeat-headers=1 -f rtp -pkt_size 1200 -sdp_file /dev/null "rtp://127.0.0.1:$port" ) & PIDS+=($!)
done
echo
echo "  viewer:  http://localhost:${HTTP##*:}/?measure     (keys 1-6: WebCodecs, MSE, LL-HLS, DASH, recordings, WebRTC)"
[ "$CAMERAS" -gt 1 ] && echo "  wall:    http://localhost:${HTTP##*:}/wall.html"
echo "  (Ctrl-C to stop)"
echo
wait
