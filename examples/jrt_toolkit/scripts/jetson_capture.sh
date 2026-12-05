#!/usr/bin/env bash
# =============================================================================
# scripts/jetson_capture.sh   [jetson] camera -> NVENC H.264 -> RTP -> jrt-push
# =============================================================================
# The encoder runs in its own gst-launch process and hands access units to
# jrt-push over RTP on loopback UDP: the marker bit gives exact AU boundaries
# with no added delay, and UDP means a stalled uplink can never back-pressure
# NVENC or the camera.
#
#   SRC=test   videotestsrc (no camera needed; first bring-up)
#   SRC=argus  CSI camera via nvarguscamerasrc (SENSOR_ID=0)
#   SRC=v4l2   USB/V4L2 camera (DEV=/dev/video0)
#   SRC=synth  jrt-synth frames with a visual timestamp (device pixel latency)
#   SRC=custom your own source in GST_SRC, ending in NVMM NV12 caps
#
#   RELAY=10.0.0.5:7000 SRC=argus W=1920 H=1080 FPS=30 KBPS=8000 scripts/jetson_capture.sh
#   CPU=3 RT=50 ...   pin jrt-push to an isolated core with SCHED_FIFO
#
# STATUS: the NVENC configuration below is field-proven on Orin NX / L4T
# R36.4.3 (the same properties and values run extensively in earlier
# pipelines). New in this script: the RTP egress (rtph264pay -> udpsink) and
# the test/argus/v4l2/synth sources. Record the first on-board run in
# docs/JRT_TOOLKIT.md section 8 (Invariants: no fabricated results).
# =============================================================================
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=${BIN:-$ROOT/build}
SRC=${SRC:-test}
W=${W:-1280}; H=${H:-720}; FPS=${FPS:-30}; KBPS=${KBPS:-6000}
RELAY=${RELAY:-127.0.0.1:7000}
RTP_PORT=${RTP_PORT:-5600}
OBJECTS=${OBJECTS:-}            # e.g. udp://127.0.0.1:5601 when jrt-track runs
TOKEN=${TOKEN:-}
CPU=${CPU:-}; RT=${RT:-}
IDR=$(( FPS / 2 > 0 ? FPS / 2 : 1 ))

command -v gst-launch-1.0 >/dev/null || { echo "gst-launch-1.0 not found (install the L4T GStreamer packages)"; exit 1; }
gst-inspect-1.0 nvv4l2h264enc >/dev/null 2>&1 || { echo "nvv4l2h264enc not available: is this a Jetson with L4T multimedia?"; exit 1; }
[ -x "$BIN/jrt-push" ] || { echo "build first: make build"; exit 1; }

NVMM="video/x-raw(memory:NVMM),format=NV12,width=$W,height=$H,framerate=$FPS/1"
FEED=""
case "$SRC" in
  test)   GST="videotestsrc is-live=true pattern=ball ! video/x-raw,width=$W,height=$H,framerate=$FPS/1 ! nvvidconv ! $NVMM" ;;
  argus)  GST="nvarguscamerasrc sensor-id=${SENSOR_ID:-0} ! $NVMM" ;;
  v4l2)   GST="v4l2src device=${DEV:-/dev/video0} ! video/x-raw,width=$W,height=$H,framerate=$FPS/1 ! nvvidconv ! $NVMM" ;;
  synth)  GST="fdsrc fd=0 ! rawvideoparse width=$W height=$H format=i420 framerate=$FPS/1 ! nvvidconv ! $NVMM"
          FEED="$BIN/jrt-synth --size ${W}x${H} --fps $FPS" ;;
  custom) GST=${GST_SRC:?set GST_SRC to a source ending in NVMM NV12 caps} ;;
  *) echo "unknown SRC=$SRC"; exit 2 ;;
esac

# P-frames only (no reorder delay in any decoder), SPS/PPS + VUI in-band so a
# viewer can join at any IDR, IDR twice a second, constant-bitrate ceiling.
ENC="nvv4l2h264enc maxperf-enable=1 insert-sps-pps=1 insert-vui=1 num-B-Frames=0 \
control-rate=1 bitrate=$((KBPS * 1000)) peak-bitrate=$((KBPS * 1100)) idrinterval=$IDR"
PAY="h264parse config-interval=-1 ! rtph264pay config-interval=-1 pt=96 mtu=1400 \
! udpsink host=127.0.0.1 port=$RTP_PORT sync=false async=false"

PUSH=("$BIN/jrt-push" --in "rtp://127.0.0.1:$RTP_PORT" --relay "$RELAY" --name "$(hostname)-$SRC")
[ -n "$OBJECTS" ] && PUSH+=(--objects "$OBJECTS")
[ -n "$TOKEN" ] && PUSH+=(--token "$TOKEN")
[ -n "$CPU" ] && PUSH+=(--cpu "$CPU")
[ -n "$RT" ] && PUSH+=(--rt "$RT")

"${PUSH[@]}" & PUSH_PID=$!
trap 'kill $PUSH_PID 2>/dev/null; wait 2>/dev/null' EXIT
sleep 0.3
echo "[capture] $SRC ${W}x${H}@${FPS} ${KBPS} kbps IDR every $IDR frames -> rtp:$RTP_PORT -> $RELAY"
# Keep the encoder process off the isolated cores (they belong to jrt-push).
if [ -n "$FEED" ]; then
  $FEED | gst-launch-1.0 -e $GST ! $ENC ! $PAY
else
  gst-launch-1.0 -e $GST ! $ENC ! $PAY
fi
