---
title: Edge Streaming + Tracking
layout: default
nav_order: 28.5
description: "jrt_toolkit: camera to NVENC to any browser through a relay, tracked objects drawn on top, latency measured per hop. SDK-free C++20, tested on x86 before the board."
---

# Edge streaming + tracking (`examples/jrt_toolkit`)

A camera on the Jetson becomes a live H.264 stream that any browser can watch through a relay, with tracked
objects drawn on top, and every hop reports its own latency. The code lives in
[examples/jrt_toolkit/](https://github.com/silicondoritos/jetson-rt-stack/tree/main/examples/jrt_toolkit); run
commands with expected output are in [Samples & Tests]({{ '/SAMPLES' | relative_url }}) §6, the wire format in
[JRT1 Protocol]({{ '/JRT_PROTOCOL' | relative_url }}).

![viewer: live stream, tracked objects with range, per-hop latency HUD]({{ '/assets/jrt/viewer.png' | relative_url }})

```
 Jetson                                                 relay (Jetson, laptop or VM)      any browser
 camera ─▶ NVENC ─▶ rtph264pay ─▶ udp:5600 ─┐           jrt-relay                         WebCodecs decode
                                            ├─▶ TCP ──▶  per-viewer queues    ── WS ──▶    canvas, no jitter buffer
 detector ─▶ udp:5602 ─▶ jrt-track ─▶ :5601 ┤   JRT1     drop to next IDR        JRT1       object overlay
                          jrt-push ◀────────┘            GOP catch-up cache               latency HUD
```

| Piece | What it does | Runs on |
|---|---|---|
| `jrt-push` | RTP/H.264 from the encoder to JRT1 frames to the relay. Exact AU boundaries from the RTP marker bit, drop-to-IDR uplink queue, reconnect with backoff, optional CPU pinning + SCHED_FIFO | Jetson |
| `jrt-track` | Detector-agnostic tracking service: detection JSON in, tracked objects out (Kalman + Hungarian, 1-Euro range smoothing) | Jetson |
| `jrt-relay` | One stream in, many viewers out. Per-viewer bounded queues, GOP cache for instant join, per-hop clock sync, static viewer + WebSocket on one port | Jetson / laptop / VM |
| `web/` | Browser viewer (WebCodecs, no `<video>` buffering), object overlay, latency HUD, glass-to-glass stamp page | browser |
| `jrt-sub` | Measuring subscriber: uplink / downlink / total latency, slow-viewer simulation, Annex-B dump | anywhere |
| `jrt-synth`, `jrt-stampread` | Synthetic camera with a visual timestamp (+ fake detections) and its decoder: pixel-to-pixel latency without a camera | anywhere |
| `libjrt` | JRT1 framing, H.264 Annex-B + RTP (RFC 6184) parsing, the drop-to-IDR send queue, GOP cache, NTP-style clock sync, percentiles + RFC 3550 jitter, WebSocket (RFC 6455), visual timestamp codec, YOLO decode + NMS, tracker, robust box depth | everywhere |

Everything is plain C++20 with **no SDK dependency**: library, apps and tests build on an x86 laptop and on the
Jetson alike. The encoder (NVENC via GStreamer) and the detector (for example the
[ZED X + Metis samples]({{ '/ZEDX_METIS_CPP' | relative_url }})) stay in their own processes and talk to the toolkit
over loopback UDP, so neither can be stalled by the network.

## Status

{: .note }
**Field-proven on Orin NX** (L4T R36.4.3, PREEMPT_RT, ZED X, Metis): the NVENC configuration (P-frames only,
SPS/PPS + VUI in-band, IDR every fps/2, bitrate ceiling) and GOP-granular dropping, from pipelines run extensively
on this hardware. **Verified on x86:** the full chain (synthetic camera, libx264, RTP, push, relay, subscriber and
headless Chrome with the tracker overlay) under ASan/UBSan and in Release; 59 C++ unit tests including a
deterministic fuzz sweep of every network-facing parser, 10 web tests, one end-to-end loopback test.
**Pending on the board:** this example's binaries and the `rtph264pay → udpsink` egress (`make test` and
`make device SRC=test` in `examples/jrt_toolkit`). Next: device numbers, a `SRC=zed` capture mode, per-frame
object/video sync, optional WebTransport egress.

## 1. Data flow

Every process is single-threaded around one `poll`/`epoll` loop: no locks, no hand-offs between threads. The only
concurrency is between processes, joined by sockets that cannot block their producer.

1. `nvv4l2h264enc` encodes, `rtph264pay` packetizes, `udpsink` sends to `127.0.0.1:5600`.
2. `jrt-push` depacketizes (single NAL, STAP-A, FU-A), closes each access unit on the marker bit, classifies it
   (IDR, SPS, PPS, codec string), wraps it in a JRT1 frame with `seq`, `src_ns` and a CRC-32, and queues it on the
   uplink.
3. `jrt-relay` stamps `relay_ns` and `uplink_us` (from its clock sync with the device), updates the GOP cache, and
   enqueues the frame on every viewer's own queue.
4. Viewers (`jrt-sub` over TCP, browsers over WebSocket) decode and measure; the browser draws each frame the
   moment it is decoded.
5. Detections (one JSON datagram per frame from any detector) go through `jrt-track`; tracked objects reach the
   viewers as a coalesced side channel and are drawn on an overlay canvas.

## 2. Why the encoder hands off over RTP on loopback

The encoder lives in its own `gst-launch-1.0` process, so the toolkit needs no GStreamer, CUDA or L4T headers and
builds and tests anywhere.

| | Annex-B over a pipe | RTP over loopback UDP (chosen) |
|---|---|---|
| AU boundary | only known when the next AU starts: **+1 frame** (33 ms at 30 fps) | marker bit on the last packet: **+0** |
| slow consumer | pipe fills, **encoder blocks** | datagrams drop, encoder never blocks |
| loss | none | possible under extreme load; detected by sequence gap, AU marked corrupt, resume at next IDR |

The Annex-B path is still supported (`jrt-push --in -`) for files and ffmpeg pipes; `h264::AuAssembler`
implements the H.264 s7.4.1.2.3 boundary rule and is tested with arbitrary chunking.

## 3. The latency policy: drop to the next IDR

`SendQueue` (`include/jrt/send_queue.hpp`) is the one place the policy lives; every outbound connection has one.

- **Congestion** is any of: queued video bytes over `max_bytes`, items over `max_items`, or the oldest unsent
  frame older than `max_age` (device uplink 200 ms, relay viewers 250 ms by default).
- On congestion every **unsent** video frame is dropped and the queue enters *waiting-key*: P-frames are refused
  until an IDR arrives, which is admitted with the `Discont` flag. Dropping one P-frame would corrupt every picture
  until the next IDR anyway, so dropping the GOP tail loses nothing that was still usable.
- A frame already partly written to the socket is never dropped; that would break the byte-stream framing.
- **Control lane.** Pong, stats, metadata and HTTP bytes ride a second lane the video policy never touches,
  served first at item boundaries. Stats and object lists are *coalesced* (latest wins), so a slow reader holds at
  most one of each.

Worst-case staleness for a viewer is about `max_age` plus one GOP (0.5 s IDR interval), and a slow viewer only ever
degrades itself.

**GOP cache.** A viewer joining mid-GOP cannot decode until the next IDR. The relay keeps the current GOP (bounded,
default 8 MB) and replays it to new viewers flagged `Catchup`; they decode those frames, which is far faster than
real time, but render only live ones. Join is near-instant and still exactly at the live edge.

## 4. Where the queue actually is

A drop policy only works where the backlog accumulates. The first loopback benchmark had a viewer reading at 20 fps
next to a 30 fps stream: after 30 s it was **8.6 s behind while the relay's queue for it showed 0 KB and zero
drops.** The backlog was in the kernel: the relay's socket send buffer and the viewer's receive buffer, both
autotuned to megabytes, held seconds of video the policy could not see.

Fix: viewer sockets on the relay and the device uplink set `TCP_NOTSENT_LOWAT` (default 64 KB, `--notsent-kb`).
Once that many bytes are unsent in the kernel, `write()` returns `EAGAIN`, so further backlog lands in the
application queue where the policy acts. Unlike shrinking `SO_SNDBUF`, it does not cap **in-flight** data, so
throughput on long, fast links (bandwidth x RTT) is unaffected. Same scenario afterwards: the slow viewer's delay is
bounded (p50 0.29 s, p99 0.96 s, 20 discontinuities) and the normal viewer has 0 discontinuities.

What the sender cannot control is a receiver that stops reading while its own receive buffer grows. Browsers read
promptly into JS; the viewer guards its side by skipping to the next IDR when its decoder queue backs up (GOP
catch-up bursts and a decoder that has not produced its first frame yet are exempt).

## 5. Clock sync and per-hop latency

Each link runs its own four-timestamp exchange (RFC 5905 s8) over JRT1 Ping/Pong: relay and device every second,
viewer and relay every 250 to 500 ms. The offset estimate takes the **minimum-delay sample of the last 16**, the
exchange with the least queueing and therefore the most symmetric, as in NTP's clock filter. Pong `t3` and its CRC
are stamped when the first byte is written, not when the pong was queued, so time spent behind a video frame is
not misread as network delay. No host needs a synchronized wall clock.

## 6. Vision path

Detectors are separate processes that emit one detection JSON per frame
([JRT1 Protocol]({{ '/JRT_PROTOCOL' | relative_url }}#objects)). `jrt-track` runs tracking-by-detection:
constant-velocity Kalman filters on box centre and size with noise scaled to the box height, Hungarian assignment
on 1 - IoU with a gate, class-aware by default. Tracks are confirmed after `min_hits` matches (only then do they
get an id) and coast on prediction for up to `max_misses` frames. Range is smoothed per track with a 1-Euro filter.

Objects are synchronized with video **by arrival, not by frame id**: the overlay shows the latest object list, so
a fast object can lead or trail its box by up to one detection interval plus jitter. Exact per-frame alignment
needs the encoder and the detector to share a frame id, which belongs in a single-process device app (roadmap).

Library pieces a device-side detector can reuse: `decode_yolo()` (anchor-free v8/v11 head, both tensor layouts,
letterbox unmapping, class-aware NMS) and `object_depth()` (nearest-coherent-cluster distance from a metric depth
map, for the `dist_m` field). The Metis runtime glue (CUDA letterbox/quantize, `libaxruntime`) is in
[ZED X + Metis C++]({{ '/ZEDX_METIS_CPP' | relative_url }}); its detections only need to be sent as the JSON
above.

## 7. Measuring latency

| name | from | to | how |
|---|---|---|---|
| **uplink** | AU complete at `jrt-push` | received by the relay | relay clock sync with the device |
| **downlink** | received by the relay | received by the viewer | viewer clock sync with the relay |
| **transport** | AU complete at `jrt-push` | received by the viewer | uplink + downlink |
| **decode** (browser) | chunk handed to `VideoDecoder` | decoded frame out | `performance.now()` |
| **pixel-to-pixel** | frame handed to the encoder | decoded pixels read back | visual timestamp, one host |
| **glass-to-glass** | photons on the camera | pixels drawn in the viewer | visual timestamp on a monitor, filmed |

**The visual timestamp.** `include/jrt/stamp.hpp` and `web/stamp.js` (same algorithm, pinned to the same golden
pattern by tests) encode wall-clock milliseconds modulo 2^32 as 48 equal cells: start `1010`, 32 value bits, CRC-8,
stop `0101`, in a light quiet zone. The decoder finds the start pattern from run lengths, measures the whole
48-cell span for a precise cell width, samples cell centres, checks start/stop/CRC, and takes the majority over
image rows. It survives H.264 at a few Mbit/s, blur, noise and resampling; a camera exposure that straddles two
displayed values fails the CRC and is skipped, never misreported. Writer and reader compare wall clocks, so they
must be on the same host; any negative age marks the run invalid.

**Codec-only baseline.** `scripts/loopback_bench.sh` measures pixel-to-pixel through the toolkit (B) and through the
same encoder and decoder joined directly by a pipe (B0). **B - B0 is what the toolkit adds**; the absolute B number
is dominated by the ffmpeg command-line decoder.

**Glass-to-glass with a real camera.**

1. On the viewing machine, open `stamp.html` from the relay full screen.
2. Point the Jetson camera at that monitor: head-on, stamp filling most of the frame, in focus, exposure short
   enough that the bars are crisp (a 60 Hz monitor changes value every 16.7 ms).
3. Open the viewer on **the same machine** with `/?measure` (or press `M`). The HUD's `glass2glass` line is the
   result, with the count of successful reads.

On the same monitor, the display's own pipeline (compositor and scan-out) delays both the stamp the camera sees and
the video you see, so it largely cancels: the result approximates camera + encode + transport + decode + draw.

## 8. Measured

x86_64 loopback (cloud VM, 2 vCPU), 1280x720 @ 30 fps, libx264 `ultrafast` + `zerolatency`, P-frames only, IDR
every 15 frames, 4 Mbit/s, Release build, 30 s per scenario (2026-12-05). Reproduce with
`scripts/loopback_bench.sh` and `scripts/browser_check.py`.

| ms | p50 | p95 | p99 |
|---|---|---|---|
| uplink, `jrt-push` to relay | 0.06 | 0.87 | 0.98 |
| downlink, relay to subscriber | 0.02 | 0.06 | 0.07 |
| **transport**, encoder output to subscriber | **0.08** | **0.92** | **1.05** |
| pixel-to-pixel through the toolkit (ffmpeg decode) | 71 | 74 | 75 |
| same encoder and decoder joined by a pipe (baseline) | 71 | 73 | 75 |
| **added by the toolkit path** (B - B0, 1 ms stamp resolution) | **0** | | |
| **pixel-to-pixel in headless Chrome** (WebCodecs, six runs) | **9 to 11** | **15 to 20** | |

Slow-viewer isolation, two subscribers at once, one reading at most 20 of 30 fps with a 64 KiB receive buffer:
the normal viewer got 901 frames with **0** discontinuities (transport p50 0.08 ms); the slow one got 601 frames,
20 discontinuities and a bounded downlink of p50 293 / p95 802 / p99 958 ms, with 295 frames dropped for it alone.

IDR frames are 1 in 15 here and about 50x the size of a P-frame (169 KB vs 3.4 KB, `ffprobe`), consistent with an
uplink p50 that stays flat while p95 jumps.

**Jetson Orin NX: pending.** To produce the device row:

```bash
cd examples/jrt_toolkit
make build && make test
make relay &                                     # relay on the Jetson itself for the first run
make device RELAY=127.0.0.1:7000 SRC=test &      # NVENC + RTP + push, no camera
build/jrt-sub --relay 127.0.0.1:7001 --secs 30 --json jetson-test.json
make device RELAY=127.0.0.1:7000 SRC=synth       # device pixel path: jrt-synth into NVENC
make device RELAY=127.0.0.1:7000 SRC=argus CPU=3 RT=50   # camera, pinned; repeat without CPU/RT to compare
```

Record module and carrier, `cat /etc/nv_tegra_release`, `uname -v` (PREEMPT_RT or not), power mode, encoder
settings, the JSON files, and for glass-to-glass the camera mode and exposure.

## 9. Running it

### Ports

| port | proto | who | purpose |
|---|---|---|---|
| 5600 | UDP, loopback | encoder to `jrt-push` | RTP/H.264 |
| 5601 | UDP, loopback | `jrt-track` to `jrt-push` | object JSON |
| 5602 | UDP, loopback | detector to `jrt-track` | detection JSON |
| 7000 | TCP | `jrt-push` to relay | ingest (one active stream; a newer ingest replaces the old one) |
| 7001 | TCP | subscribers | JRT1 subscribers (`jrt-sub`, recorders, chained relays) |
| 8080 | TCP | browsers | viewer page + `/ws` |

### Device pipeline

`scripts/jetson_capture.sh` (or `make device`) starts `jrt-push`, then:

```
<source> ! nvv4l2h264enc maxperf-enable=1 insert-sps-pps=1 insert-vui=1 num-B-Frames=0
           control-rate=1 bitrate=<kbps*1000> peak-bitrate=<kbps*1100> idrinterval=<fps/2>
         ! h264parse config-interval=-1 ! rtph264pay config-interval=-1 pt=96 mtu=1400
         ! udpsink host=127.0.0.1 port=5600 sync=false async=false
```

Sources: `SRC=test` (videotestsrc, no camera), `argus` (CSI, `SENSOR_ID`), `v4l2` (`DEV`), `synth` (visual
timestamp into NVENC), `custom` (`GST_SRC` ending in NVMM NV12 caps). No B-frames means no reorder delay in any
decoder; SPS/PPS and VUI in-band let a viewer join at any IDR; IDR twice a second bounds recovery after any drop;
the bitrate ceiling keeps a burst from saturating the uplink.

### RT pinning

The image isolates CPUs 1 to 5 ([RT Tuning]({{ '/RT_KERNEL_OPTIMIZATION' | relative_url }})). Put `jrt-push` on one of
them with real-time priority and leave the encoder process and the rest of the system on the housekeeping cores:

```bash
make device RELAY=... SRC=argus CPU=3 RT=50        # jrt-push --cpu 3 --rt 50
```

`--rt` needs `CAP_SYS_NICE` (or root); the app logs a warning and continues if it is refused. Whether pinning
changes the uplink tail on a loaded board is a claim to measure before stating: compare `jrt-sub --json` with and
without it.

### systemd

```ini
# /etc/systemd/system/jrt-push.service
[Unit]
Description=jrt device capture
After=network-online.target
Wants=network-online.target

[Service]
Environment=RELAY=relay.example.net:7000 SRC=argus W=1920 H=1080 FPS=30 KBPS=8000 CPU=3 RT=50
Environment=BIN=/home/j/jetson-rt-stack/examples/jrt_toolkit/build
ExecStart=/home/j/jetson-rt-stack/examples/jrt_toolkit/scripts/jetson_capture.sh
Restart=always
RestartSec=2
AmbientCapabilities=CAP_SYS_NICE

[Install]
WantedBy=multi-user.target
```

The relay on a VM: `jrt-relay --token ${JRT_TOKEN} --http 127.0.0.1:8080` behind a TLS reverse proxy.

### Viewing and security

- Browsers expose WebCodecs only in a **secure context**: https or localhost. From another machine use
  `ssh -L 8080:localhost:8080 <relay-host>` and open `http://localhost:8080/`, or put a TLS reverse proxy (Caddy,
  nginx; WebSocket upgrade allowed) in front of the relay.
- Without `--token` anyone who can reach the ports can publish or watch; the relay says so at startup. With
  `--token`, ingest and TCP subscribers send a Hello frame and browsers use `/?t=SECRET`. The token is compared in
  constant time but travels in clear text without TLS.
- Carry the device uplink over a VPN (WireGuard/Tailscale) or keep ingest on a private interface; the relay does
  not terminate TLS itself.
- The static server serves only sanitized paths under `--web` (`[A-Za-z0-9._-/]`, no dot-segments or dotfiles,
  `realpath`-confined, at most 8 MiB per file).

### Troubleshooting

| symptom | check |
|---|---|
| viewer says "waiting for video" | relay log shows `ingest connected`? `jrt-push` log shows `in N fps`? If `aus` grows but `link down`, the relay address or firewall is wrong |
| `corrupt` count rising in `jrt-push` | RTP loss on loopback: the encoder bursts faster than `jrt-push` reads. Pin `jrt-push` (`CPU=`), or lower the bitrate |
| frequent `discont` for every viewer | the uplink cannot carry the bitrate: lower `KBPS`, or raise `--max-queue-ms` on `jrt-push` to trade latency for smoothness |
| one viewer stutters, others fine | expected: that viewer's path is slow and the relay drops for it alone (`you.dropped` in its stats) |
| viewer says WebCodecs needs a secure context | use the ssh tunnel or a TLS proxy (above) |
| `glass2glass` shows no reads | stamp not in frame, too small (cells under ~3 px), or blurred: fill more of the frame, focus, shorten exposure |
| element or property rejected by `gst-launch` | a different L4T version: `gst-inspect-1.0 nvv4l2h264enc` lists what it accepts |

## 10. Invariants

Rules for changing this example, on top of [CONTRIBUTING](https://github.com/silicondoritos/jetson-rt-stack/blob/main/CONTRIBUTING.md):

- **No fabricated results.** Numbers, "builds" and "passes" come from a run you did, with the command next to it.
  "Works on the Jetson" needs `scripts/jetson_verify.sh` (exit 0) or a `make device` log from a real board; exit 2
  from the verify script means BLOCKED, not passed.
- **Nothing downstream may stall the camera or the encoder.** The encoder hands off over UDP; every queue between
  encoder and viewer is bounded and drops to the next IDR. An unbounded buffer, a blocking write on the capture
  path, or a kernel buffer the policy cannot see is a bug.
- **Drop-policy invariants:** a partially written frame is never dropped; after a drop only an IDR is admitted, and
  it carries `Discont`; a slow viewer never affects another. `tests/test_queue.cpp` and scenario C of
  `scripts/loopback_bench.sh` pin these.
- **No new third-party dependency** in the library or apps without discussion; the SDK-free build is a feature.
- Wire format changes bump the JRT1 version byte and update the protocol page, `web/wire.js` and
  `tests/test_wire.cpp` together. The visual timestamp layout is shared by C++ and JS and pinned by a golden test
  on both sides.
- Build provenance (version, git revision) is injected by CMake, never hardcoded.

## 11. Alternatives considered

**WebRTC.** The usual answer for browser video, with congestion control, FEC/NACK and no head-of-line blocking. It
also brings ICE/STUN/TURN, DTLS-SRTP and SDP, and a relay of this shape would need an SFU. For links that are
mostly clean (LAN, wired uplinks, a VPN), TCP + WebSocket with GOP-granular dropping gives bounded latency with a
small, inspectable system that works through any proxy. On lossy cellular or long-haul links, TCP's in-order
delivery turns one lost packet into a stall for everything behind it; that is where WebRTC, or **WebTransport**
(QUIC, one stream per GOP so a loss only stalls its own GOP), is the better egress. The JRT1 framing, GOP cache,
per-viewer policy and clock sync carry over unchanged.

**SRT / RIST.** Good contribution protocols for device to relay over the internet (ARQ with a latency budget). A
reasonable replacement for the TCP uplink; browsers cannot speak them, so the relay egress stays as is.

**Burned-in overlays.** Drawing boxes before encoding is simpler and frame-exact, but costs bitrate on
high-contrast edges, cannot be toggled, and puts drawing on the device.

**Threads per connection.** Unnecessary at these rates (tens of viewers, about 1 MB/s each): one event loop has no
locking, no cross-thread queues, and deterministic behaviour under test.
