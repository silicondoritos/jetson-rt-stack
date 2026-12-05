#!/usr/bin/env bash
# =============================================================================
# scripts/demo.sh   the whole pipeline on one machine, no camera, no Jetson
# =============================================================================
# jrt-synth (camera + fake detector) -> ffmpeg libx264 -> RTP -> jrt-push
#   -> jrt-relay -> browser at http://localhost:8080/?measure
# and synth detections -> jrt-track -> jrt-push --objects -> overlay.
# Ctrl-C stops everything.
# =============================================================================
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B=${BIN:-$ROOT/build}
SIZE=${SIZE:-1280x720}; FPS=${FPS:-30}; BITRATE=${BITRATE:-4M}; HTTP=${HTTP:-0.0.0.0:8080}
command -v ffmpeg >/dev/null || { echo "needs ffmpeg with libx264"; exit 1; }
[ -x "$B/jrt-relay" ] || { echo "build first: make build"; exit 1; }
PIDS=()
trap 'for p in "${PIDS[@]}"; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null' EXIT INT TERM
"$B/jrt-relay" --http "$HTTP" --web "$ROOT/web" & PIDS+=($!)
sleep 0.3
"$B/jrt-push" --in rtp://127.0.0.1:5600 --objects udp://127.0.0.1:5601 & PIDS+=($!)
"$B/jrt-track" --labels "$ROOT/data/coco80.txt" & PIDS+=($!)
sleep 0.3
( "$B/jrt-synth" --size "$SIZE" --fps "$FPS" --dets udp://127.0.0.1:5602 |
  ffmpeg -hide_banner -loglevel warning -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
    -c:v libx264 -preset ultrafast -tune zerolatency -g $((FPS / 2)) -bf 0 -b:v "$BITRATE" \
    -x264-params repeat-headers=1 -f rtp -pkt_size 1200 -sdp_file /dev/null rtp://127.0.0.1:5600 ) & PIDS+=($!)
echo
echo "  viewer:  http://localhost:${HTTP##*:}/?measure     (Ctrl-C to stop)"
echo
wait
