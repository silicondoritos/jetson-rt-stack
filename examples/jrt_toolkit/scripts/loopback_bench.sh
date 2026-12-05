#!/usr/bin/env bash
# =============================================================================
# scripts/loopback_bench.sh   reproducible loopback latency benchmark
# =============================================================================
# Everything on ONE host over loopback, so it measures the software path, not
# a network. Three scenarios, each with fresh processes:
#
#   A transport    synth -> x264 -> RTP -> push -> relay -> jrt-sub
#                  per-hop uplink / downlink / total from the JRT1 timestamps
#   B pixel        same chain, then jrt-sub -> ffmpeg decode -> jrt-stampread
#                  (visual timestamp: frame hand-off to encoder -> decoded pixels)
#   C isolation    two viewers at once, one deliberately slow (--slow-ms);
#                  the fast one must see zero discontinuities
#
# On x86 the encoder is software libx264 (ultrafast, zerolatency). On a Jetson
# run it with ENC=nvenc only if your ffmpeg has a working Jetson encoder;
# otherwise the device numbers come from scripts/jetson_capture.sh instead.
#
#   scripts/loopback_bench.sh [BUILD_DIR] [SECS]      -> bench/loopback-*.json
# =============================================================================
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B=${1:-$ROOT/build-release}
SECS=${2:-30}
SIZE=${SIZE:-1280x720}
FPS=${FPS:-30}
BITRATE=${BITRATE:-4M}
SLOW_MS=${SLOW_MS:-50}
OUT=$ROOT/bench
mkdir -p "$OUT"
T=$(mktemp -d)
PIDS=()
# kill each job AND its children (the synth | ffmpeg pipeline lives in a subshell)
stop_all() { for p in "${PIDS[@]}"; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done; wait 2>/dev/null; PIDS=(); }
trap 'stop_all; rm -rf "$T"' EXIT

command -v ffmpeg >/dev/null || { echo "needs ffmpeg"; exit 1; }
[ -x "$B/jrt-relay" ] || { echo "build first: cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release"; exit 1; }

start_chain() {  # $1 = scenario tag
  "$B/jrt-relay" --ingest 127.0.0.1:17100 --sub 127.0.0.1:17101 --http off --log-every 3600 >"$T/$1-relay.log" 2>&1 & PIDS+=($!)
  sleep 0.3
  "$B/jrt-push" --in rtp://127.0.0.1:15700 --relay 127.0.0.1:17100 --stats-every 3600 >"$T/$1-push.log" 2>&1 & PIDS+=($!)
  sleep 0.3
  ( "$B/jrt-synth" --size "$SIZE" --fps "$FPS" --secs $((SECS + 6)) 2>"$T/$1-synth.log" |
    ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
      -c:v libx264 -preset ultrafast -tune zerolatency -g $((FPS / 2)) -bf 0 -b:v "$BITRATE" \
      -x264-params repeat-headers=1 -f rtp -pkt_size 1200 -sdp_file "$T/s.sdp" rtp://127.0.0.1:15700 \
      >"$T/$1-ffmpeg.log" 2>&1 ) & PIDS+=($!)
  sleep 1.5
}

echo "== A transport ($SECS s)"
start_chain A
"$B/jrt-sub" --relay 127.0.0.1:17101 --secs "$SECS" --json "$T/A.json" 2>/dev/null
stop_all

echo "== B pixel-to-pixel ($SECS s)"
start_chain B
W=${SIZE%x*}; H=${SIZE#*x}
"$B/jrt-sub" --relay 127.0.0.1:17101 --secs "$SECS" --out - 2>/dev/null |
  ffmpeg -hide_banner -loglevel error -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 \
    -threads 1 -f h264 -i - -f rawvideo -pix_fmt gray - |
  "$B/jrt-stampread" --size "$SIZE" --skip $((FPS * 2)) --json "$T/B.json" 2>/dev/null
stop_all

echo "== B0 codec-only baseline: same encoder and decoder, joined by a pipe ($SECS s)"
"$B/jrt-synth" --size "$SIZE" --fps "$FPS" --secs "$SECS" 2>/dev/null |
  ffmpeg -hide_banner -loglevel error -f rawvideo -pix_fmt yuv420p -s "$SIZE" -r "$FPS" -i - \
    -c:v libx264 -preset ultrafast -tune zerolatency -g $((FPS / 2)) -bf 0 -b:v "$BITRATE" \
    -x264-params repeat-headers=1 -flush_packets 1 -f h264 - |
  ffmpeg -hide_banner -loglevel error -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 \
    -threads 1 -f h264 -i - -f rawvideo -pix_fmt gray - |
  "$B/jrt-stampread" --size "$SIZE" --skip $((FPS * 2)) --json "$T/B0.json" 2>/dev/null

echo "== C isolation: one normal viewer + one viewer sleeping ${SLOW_MS} ms per frame ($SECS s)"
start_chain C
# The slow viewer reads 1 frame per SLOW_MS with a 64 KB receive buffer: a
# constrained path. Without a receive cap the kernel would absorb seconds of
# video on the RECEIVER side, which no sender-side policy can see.
"$B/jrt-sub" --relay 127.0.0.1:17101 --secs "$SECS" --slow-ms "$SLOW_MS" --rcvbuf-kb 64 --json "$T/C-slow.json" 2>/dev/null &
SLOW=$!
"$B/jrt-sub" --relay 127.0.0.1:17101 --secs "$SECS" --json "$T/C-fast.json" 2>/dev/null
wait $SLOW
stop_all

STAMP=$(date -u +%Y%m%dT%H%M%SZ)
HOST=$(uname -m)-$(nproc)c
RESULT="$OUT/loopback-$HOST-$STAMP.json"
python3 - "$T" "$RESULT" "$SIZE" "$FPS" "$BITRATE" "$SECS" "$SLOW_MS" <<'EOF'
import json, sys, platform, os, subprocess
T, out, size, fps, br, secs, slow = sys.argv[1:8]
L = lambda n: json.load(open(os.path.join(T, n)))
cpu = "unknown"
try:
    cpu = [l.split(":", 1)[1].strip() for l in open("/proc/cpuinfo") if l.startswith(("model name", "Model"))][0]
except Exception:
    pass
r = {
    "host": {"machine": platform.machine(), "cpu": cpu, "cores": os.cpu_count(), "kernel": platform.release()},
    "config": {"size": size, "fps": int(fps), "bitrate": br, "seconds": int(secs), "encoder": "libx264 ultrafast zerolatency, P-only, IDR every fps/2", "slow_ms": float(slow)},
    "A_transport": L("A.json"),
    "B_pixel_to_pixel": L("B.json"),
    "B0_codec_only_baseline": L("B0.json"),
    "C_isolation": {"fast": L("C-fast.json"), "slow": L("C-slow.json")},
}
json.dump(r, open(out, "w"), indent=2)
a, b, cf, cs = r["A_transport"], r["B_pixel_to_pixel"], r["C_isolation"]["fast"], r["C_isolation"]["slow"]
f = lambda s: "%.2f / %.2f / %.2f" % (s["p50"], s["p95"], s["p99"])
print("\n| measurement (ms, p50 / p95 / p99) | value |")
print("|---|---|")
print("| A uplink (push -> relay) | %s |" % f(a["uplink_ms"]))
print("| A downlink (relay -> sub) | %s |" % f(a["downlink_ms"]))
print("| A total transport | %s |" % f(a["total_ms"]))
print("| B pixel-to-pixel (x264 enc + transport + ffmpeg dec) | %s |" % f(b["pixel_to_pixel_ms"]))
b0 = r["B0_codec_only_baseline"]
print("| B0 same codec pair joined by a pipe (baseline) | %s |" % f(b0["pixel_to_pixel_ms"]))
print("| B - B0 at p50 (what the toolkit path adds) | %.2f |" % (b["pixel_to_pixel_ms"]["p50"] - b0["pixel_to_pixel_ms"]["p50"]))
print("| B stamp decoded | %d / %d frames |" % (b["decoded"], b["frames"]))
print("| C fast viewer: frames, discontinuities | %d, %d |" % (cf["frames"], cf["discontinuities"]))
print("| C slow viewer: frames, discontinuities | %d, %d |" % (cs["frames"], cs["discontinuities"]))
print("| C fast viewer total transport | %s |" % f(cf["total_ms"]))
print("| C slow viewer downlink (bounded by the drop policy) | %s |" % f(cs["downlink_ms"]))
print("| C slow viewer: frames dropped for it by the relay | %s |" % cs.get("relay_stats", {}).get("you", {}).get("dropped", "?"))
print("\nhost: %s, %s cores, %s   ->  %s" % (cpu, os.cpu_count(), platform.machine(), out))
EOF
