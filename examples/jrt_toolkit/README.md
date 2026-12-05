# jrt_toolkit

Live video from cameras on Jetsons (or plain IP cameras) to a browser, through one small relay, with tracked
objects drawn on top. I built it because I wanted to know where the latency in a camera pipeline actually goes, so
every hop measures itself.

Each camera is ingested once and you can watch it six different ways. Here's what I measured on a laptop
(glass-to-glass, median):

| path | latency | when I'd use it |
|---|---|---|
| WebCodecs over WebSocket | 12 ms | someone driving a robot or watching a gate live |
| WebRTC (WHEP) | 16 ms, and 14 ms with 10 % packet loss | Wi-Fi or cellular, where packets get lost |
| MSE over WebSocket | 71 ms | browsers without WebCodecs |
| LL-HLS | 673 ms | lots of viewers, CDNs, iPhones |
| DASH | 2 s | TVs and DASH-only players |
| recordings | - | going back to see what happened |

The scale test that surprised me: one relay process on an M1 took 250 cameras and 1,000 viewers, packaging and
recording all of it, at 41 % of one core and 295 MB. p99 end to end was 2.6 ms. Methods and the rest of the numbers
are in [docs/JRT_TOOLKIT.md](../../docs/JRT_TOOLKIT.md) §8.

## What's in here

- `jrt-push` sits next to the camera. It takes RTP from the encoder (or pulls an IP camera over RTSP) and sends
  frames to the relay. If the uplink can't keep up it drops to the next keyframe instead of falling behind.
- `jrt-relay` is the middle. Streams come in, viewers go out, and each viewer has its own queue so one slow
  viewer can't hold up the others. It serves the WebSocket paths, LL-HLS, DASH and WebRTC, and can record.
- `jrt-track` turns per-frame detections from any detector into tracked objects (Kalman filter + Hungarian
  matching).
- `web/` is the viewer. Keys 1-6 switch paths, and it shows the same latency numbers on all of them.
  `wall.html` shows every camera at once.
- Test tools: `jrt-synth` is a fake camera that stamps the time into each frame, `jrt-stampread` reads it back,
  `jrt-sub` and `jrt-load` measure the relay, `jrt-mux` writes fMP4.

It's C++23 with no vendor SDK, so everything builds and runs on Linux or macOS, not just the Jetson. The one
optional library is OpenSSL 3, for WebRTC encryption. Without it, everything else still works. The encoder runs in
its own GStreamer process and hands frames over on loopback UDP, so nothing on the network side can stall it.

![viewer](../../docs/assets/jrt/viewer.png)

## Running it

```bash
make build && make test          # unit tests plus the end-to-end ones (needs ffmpeg for some)

# no camera or Jetson needed: fake cameras -> relay -> your browser
CAMERAS=4 RECORD=/tmp/jrt-rec make demo     # open http://localhost:8080/?measure

# on the Jetson
make relay &
make device RELAY=127.0.0.1:7000 SRC=test              # test pattern through NVENC
make device RELAY=127.0.0.1:7000 SRC=argus CPU=3 RT=50   # CSI camera, pinned to core 3

# an IP camera
build/jrt-push --in 'rtsp://user:pass@192.168.1.64/stream1' --stream gate --relay 127.0.0.1:7000

# any HLS player
ffplay http://<relay>:8080/live/live/index.m3u8

make scale STREAMS=80            # lots of cameras and viewers at once
make sanitize && make tsan       # everything again under ASan/UBSan and TSan
```

To watch from another machine, use `ssh -L 8080:localhost:8080 <jetson>` and open `http://localhost:8080/`.
WebCodecs needs https or localhost; the other paths work over plain http.

## Where it stands

The NVENC settings and keyframe-dropping are what I've run for a long time on an Orin NX with a ZED X and a Metis
card. The rest of this code has only run off the board so far. Tests include sanitizers,
ffmpeg decoding the output, and real players. Still missing:

- numbers from the Jetson itself
- RTSP against a real camera (so far only a stand-in I wrote for the tests)
- WebRTC over a real lossy network (the loss in my numbers is simulated) and in Safari/Firefox

The long version, with design decisions, measurements, ops notes and what I chose not to do, is in
[docs/JRT_TOOLKIT.md](../../docs/JRT_TOOLKIT.md). The wire format is in
[docs/JRT_PROTOCOL.md](../../docs/JRT_PROTOCOL.md).
