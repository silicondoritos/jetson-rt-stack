# jrt_toolkit   edge streaming + tracking, measured per hop

A camera on the Jetson becomes a live H.264 stream that any browser can watch through a relay, with tracked
objects drawn on top and every hop reporting its own latency:

- **`jrt-push`**   encoder output (RTP on loopback) to JRT1 frames to the relay; drop-to-next-IDR uplink,
  reconnect with backoff, optional `--cpu`/`--rt` pinning on the isolated cores.
- **`jrt-relay`**   one stream in, many viewers out: per-viewer bounded queues, GOP catch-up for instant join,
  per-hop clock sync, static viewer + WebSocket on one port.
- **`jrt-track`**   detector-agnostic tracking: detection JSON in, tracked objects out (Kalman + Hungarian,
  1-Euro range smoothing). Feed it from the [ZED X + Metis samples](../zedx_metis_cpp/) or any detector.
- **`web/`**   WebCodecs viewer with no jitter buffer, object overlay, latency HUD, glass-to-glass stamp page.
- **`jrt-sub`, `jrt-synth`, `jrt-stampread`**   measuring subscriber, synthetic camera with a visual timestamp,
  and its decoder: pixel-to-pixel latency without a camera.

Plain C++20 with **no SDK dependency**: the library, all apps and all tests build on an x86 laptop exactly as on
the Jetson. NVENC runs in its own `gst-launch-1.0` process and hands off over loopback UDP, so nothing downstream
can stall the encoder.

![viewer](../../docs/assets/jrt/viewer.png)

## Build & run

```bash
make build && make test          # library, apps, 59 unit tests + web tests + end-to-end loopback

# anywhere with ffmpeg (no camera, no Jetson): synthetic camera + detector -> relay -> browser
make demo                        # then open http://localhost:8080/?measure

# on the Jetson
make relay &                                         # 7000 ingest, 7001 subscribers, 8080 viewer
make device RELAY=127.0.0.1:7000 SRC=test            # videotestsrc -> NVENC -> RTP -> jrt-push
make device RELAY=127.0.0.1:7000 SRC=argus CPU=3 RT=50   # CSI camera, jrt-push pinned to core 3
build/jrt-sub --relay 127.0.0.1:7001 --secs 30 --json run.json   # per-hop latency summary
```

View from a laptop through `ssh -L 8080:localhost:8080 <jetson>` and `http://localhost:8080/` (browsers expose
WebCodecs only on https or localhost). `make` lists every target, including `bench` (reproducible loopback
benchmark), `browser-check` (headless Chrome) and `jetson-verify` (rsync, build and test on the board from a laptop).

## Status

The NVENC configuration and GOP-granular dropping are **field-proven** on Orin NX (L4T R36.4.3, PREEMPT_RT, ZED X,
Metis). The full chain is **verified on x86** under ASan/UBSan and in Release: transport p50 0.08 ms / p99 1.05 ms,
pixel-to-pixel 9 to 11 ms p50 in headless Chrome, 0 ms added over a direct encoder-to-decoder pipe. **Pending on the
board:** this example's binaries and the RTP egress; the first device numbers go into the docs.

## Full documentation

Architecture, the drop-to-IDR policy, the kernel-buffer finding behind `TCP_NOTSENT_LOWAT`, clock sync, the vision
path, latency measurement, operations, security and measured results are in
**[docs/JRT_TOOLKIT.md](../../docs/JRT_TOOLKIT.md)**. The wire format is
**[docs/JRT_PROTOCOL.md](../../docs/JRT_PROTOCOL.md)**. Run commands with expected output:
**[docs/SAMPLES.md](../../docs/SAMPLES.md)** §6.
