#!/usr/bin/env bash
# =============================================================================
# scripts/cmaf_check.sh BUILD_DIR   fMP4/CMAF conformance (CTest: cmaf)
# =============================================================================
# Encodes a test clip with libx264 (Baseline 720p and High 1080p, cropped),
# muxes it with jrt-mux in both layouts (one fragment per frame, as the MSE
# path sends, and one per GOP, as the segmenter writes), and requires that
# ffprobe reads the expected size, rate and frame count and that every decoded
# frame is bit-identical to decoding the elementary stream directly.
# Exit 77 (skipped) without ffmpeg/libx264.
# =============================================================================
set -u
B=${1:?usage: cmaf_check.sh BUILD_DIR}
if ! command -v ffmpeg >/dev/null || ! command -v ffprobe >/dev/null ||
   ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx264; then
  echo "SKIP: ffmpeg/ffprobe with libx264 not found"; exit 77
fi
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
rc=0
for spec in "1280x720 baseline 15" "1920x1080 high 30"; do
  set -- $spec; size=$1; prof=$2; gop=$3
  ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=$size:rate=30" -t 3 -pix_fmt yuv420p \
    -c:v libx264 -profile:v "$prof" -preset ultrafast -g "$gop" -bf 0 -x264-params repeat-headers=1 -f h264 "$T/in.h264"
  ffmpeg -v error -i "$T/in.h264" -f framemd5 - | grep -v '^#' | awk -F, '{print $6}' > "$T/ref.md5"
  for frag in 1 gop; do
    "$B/jrt-mux" --fps 30 --frag "$frag" < "$T/in.h264" > "$T/out.mp4" 2>/dev/null || { echo "  FAIL jrt-mux $size $frag"; rc=1; continue; }
    got=$(ffprobe -v error -count_frames -select_streams v -show_entries stream=width,height,nb_read_frames,r_frame_rate \
          -of csv=p=0 "$T/out.mp4")
    want="${size%x*},${size#*x},30/1,90"
    ffmpeg -v error -i "$T/out.mp4" -f framemd5 - | grep -v '^#' | awk -F, '{print $6}' > "$T/out.md5"
    if [ "$got" = "$want" ] && cmp -s "$T/ref.md5" "$T/out.md5"; then
      echo "  ok   $size $prof, fragment per $frag: $got, frames bit-identical"
    else
      echo "  FAIL $size $prof, fragment per $frag: got '$got' want '$want'"; rc=1
    fi
  done
done
[ $rc -eq 0 ] && echo PASS
exit $rc
