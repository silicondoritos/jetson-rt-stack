---
title: Edge Streaming + Tracking
layout: default
nav_order: 28.5
description: "jrt_toolkit: live video from Jetson or RTSP cameras to any browser through one small relay, six ways to watch, tracked objects on top, latency measured at every hop. C++23, no vendor SDK."
---

# Edge streaming + tracking (`examples/jrt_toolkit`)

This takes live H.264 from cameras on Jetsons (or from IP cameras over RTSP), passes it through one small relay,
and lets any browser or player watch it, with tracked objects drawn on top. Every hop measures its own latency,
because the original question was where the delay in a camera pipeline actually comes from.

Each camera is ingested once and can be watched six ways: frame by frame over a WebSocket (WebCodecs, about 10 ms
on a LAN, or MSE), over WebRTC for links that drop packets, as LL-HLS or DASH for players and CDNs, and from
rolling recordings. The code is in
[examples/jrt_toolkit/](https://github.com/silicondoritos/jetson-rt-stack/tree/main/examples/jrt_toolkit), commands
with expected output are in [Samples & Tests]({{ '/SAMPLES' | relative_url }}) §6, and the wire format is in
[JRT1 Protocol]({{ '/JRT_PROTOCOL' | relative_url }}).

![viewer: live stream, tracked objects with range, per-hop latency HUD]({{ '/assets/jrt/viewer.png' | relative_url }})

```
 Jetson (one per camera)                              relay (Jetson, laptop or VM)           any browser / player
 camera ─▶ NVENC ─▶ rtph264pay ─▶ udp:5600 ─┐         jrt-relay, many named streams
                                            ├─▶ TCP ─▶ per-viewer queues ─── WS, JRT1 ───▶ WebCodecs: canvas, no buffer
 detector ─▶ udp:5602 ─▶ jrt-track ─▶ :5601 ┤  JRT1    drop to next IDR  ─── WS, CMAF ───▶ MSE <video>
 IP camera ─▶ RTSP (RTP interleaved) ───────┤          one UDP port      ─── SRTP, WHEP ─▶ WebRTC: NACK repairs loss
                          jrt-push ◀────────┘          GOP catch-up      ─── LL-HLS ─────▶ hls.js, Safari/iOS, CDNs
                                                       CMAF packager     ─── DASH ───────▶ dash.js, TVs
                                                       recorder thread   ─── /rec VOD ───▶ any HLS player
                                                         └─▶ disk: <stream>/<day>/<start>_<dur>_<init>.m4s
```

The programs:

- `jrt-push` runs next to the camera. It reads RTP from the encoder (or pulls an IP camera over RTSP), cuts it into
  frames on the RTP marker bit, and sends them to the relay. When the uplink falls behind it drops to the next
  keyframe. It reconnects on its own and can be pinned to a core with real-time priority.
- `jrt-track` turns detections from any detector into tracks (Kalman filter, Hungarian matching, a 1-Euro filter
  on range).
- `jrt-relay` takes many named streams in and serves many viewers. Each viewer gets its own bounded queue, new
  viewers start from a cached GOP so they don't wait for a keyframe, and the relay keeps its clock in sync with
  each device and viewer. One HTTP port serves the viewer page, the WebSocket paths, LL-HLS, DASH, WHEP and a JSON
  API; WebRTC media goes over one UDP port. It can record too.
- `web/` is the viewer: six paths, the same latency readout on each, a stream picker, a recordings timeline, the
  object overlay, a page to film for glass-to-glass, and a camera wall.
- Tools for testing and measuring: `jrt-synth` (a fake camera that writes the time into each frame) and
  `jrt-stampread` (reads it back), `jrt-sub` (a subscriber that measures each hop), `jrt-load` (hundreds of
  cameras and viewers from one process), `jrt-mux` (the relay's fMP4 writer as a file tool).

Most of the work is in `libjrt`, which all of these share: H.264 and RTP parsing and packetizing, the RTSP
client, the WebRTC pieces, the fMP4/CMAF writer and LL-HLS/DASH packager, the recorder, the send queue, the clock
sync, the event loop, the tracker and YOLO decoding.

It's plain C++23 and doesn't need any vendor SDK, so it builds and tests on Linux (x86_64, aarch64) and macOS
with GCC 14+ or Clang 18+. The encoder (NVENC through GStreamer) and the detector (for example the
[ZED X + Metis samples]({{ '/ZEDX_METIS_CPP' | relative_url }})) run as separate processes and talk to it over
loopback UDP, so the network can never stall them. The only optional library is OpenSSL 3, which the WebRTC path
needs for DTLS and SRTP. Build without it (or with `-DJRT_WEBRTC=OFF`) and everything else still works; `/whep`
just answers 501.

## Status

{: .note }
What's been run on real hardware: the NVENC settings (P-frames only, SPS/PPS and VUI in-band, an IDR every half
second, a bitrate cap) and the keyframe-dropping, which I've used for a long time on an Orin NX (L4T R36.4.3,
PREEMPT_RT, ZED X, Metis). Everything else here has so far only run off the board: on an M1 Mac, and in a CI
workflow set up for x86_64 and aarch64 Linux. That includes 118 unit tests (with fuzzing of every parser that
reads network input) under ASan/UBSan, TSan and Release, ffmpeg decoding the fMP4 output bit for bit, the relay
against real clients (ffmpeg on LL-HLS and DASH, a JRT1 subscriber), recordings surviving a restart, an RTSP session against a stand-in
camera, WebRTC with 10 % of packets dropped, and a 32-camera scale test. All six paths were measured in Chrome
(§8).

Not tried yet: RTSP against a real camera or another server; WebRTC in Safari or Firefox, through a NAT, or on a
network that actually loses packets (the loss in §8 is simulated); and this example's binaries on the Jetson
(`make test` and `make device SRC=test` there). After that: device numbers, a ZED capture mode, per-frame sync
between objects and video, HEVC, maybe WebTransport.

## 1. Data flow

Every network path runs on one event loop per process (`epoll` on Linux, `kqueue` on macOS): no locks on the hot
path, no hand-offs between threads. The one exception is disk: with `--record`, the relay's loop hands closed
segments to a writer thread over a bounded lock-free queue and reads recordings through a small I/O pool, so a
stalled disk can cost recordings but never live latency (§11). Everything else is concurrency between processes,
joined by sockets that cannot block their producer.

1. `nvv4l2h264enc` encodes, `rtph264pay` packetizes, `udpsink` sends to `127.0.0.1:5600`.
2. `jrt-push` depacketizes (single NAL, STAP-A, FU-A), closes each access unit on the marker bit, classifies it
   (IDR, SPS, PPS, codec string), wraps it in a JRT1 frame with `seq`, `src_ns` and a CRC-32, and queues it on the
   uplink.
3. `jrt-relay` stamps `relay_ns` and `uplink_us` (from its clock sync with the device), updates the stream's GOP
   cache, enqueues the frame on every viewer's own queue, wraps it as a CMAF fragment for MSE viewers, and feeds
   the stream's packager, which publishes LL-HLS parts and segments (and hands closed segments to the recorder).
4. Viewers (`jrt-sub` over TCP, browsers over WebSocket) decode and measure; the browser draws each frame the
   moment it is decoded. HTTP players pull the same picture as CMAF parts and segments.
5. Detections (one JSON datagram per frame from any detector) go through `jrt-track`; tracked objects reach the
   viewers as a coalesced side channel and are drawn on an overlay canvas.

## 2. Why the encoder hands off over RTP on loopback

The encoder lives in its own `gst-launch-1.0` process, so the toolkit needs no GStreamer, CUDA or L4T headers and
builds and tests anywhere.

| | Annex-B over a pipe | RTP over loopback UDP (chosen) |
|---|---|---|
| AU boundary | only known when the next AU starts: +1 frame (33 ms at 30 fps) | marker bit on the last packet: +0 |
| slow consumer | pipe fills, encoder blocks | datagrams drop, encoder never blocks |
| loss | none | possible under extreme load; detected by sequence gap, AU marked corrupt, resume at next IDR |

The Annex-B path is still supported (`jrt-push --in -`) for files and ffmpeg pipes; `h264::AuAssembler`
implements the H.264 s7.4.1.2.3 boundary rule and is tested with arbitrary chunking.

## 3. The latency policy: drop to the next IDR

`SendQueue` (`include/jrt/send_queue.hpp`) is the one place the policy lives; every outbound connection has one.

- Congestion is any of: queued video bytes over `max_bytes`, items over `max_items`, or the oldest unsent
  frame older than `max_age` (device uplink 200 ms, relay viewers 250 ms by default).
- On congestion every unsent video frame is dropped and the queue enters *waiting-key*: P-frames are refused
  until an IDR arrives, which is admitted with the `Discont` flag. Dropping one P-frame would corrupt every picture
  until the next IDR anyway, so dropping the GOP tail loses nothing that was still usable.
- A frame already partly written to the socket is never dropped; that would break the byte-stream framing.
- Control lane. Pong, stats, metadata and HTTP bytes ride a second lane the video policy never touches,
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
application queue where the policy acts. Unlike shrinking `SO_SNDBUF`, it does not cap in-flight data, so
throughput on long, fast links (bandwidth x RTT) is unaffected. Same scenario afterwards: the slow viewer's delay is
bounded (p50 0.29 s, p99 0.96 s, 20 discontinuities) and the normal viewer has 0 discontinuities.

What the sender cannot control is a receiver that stops reading while its own receive buffer grows. Browsers read
promptly into JS; the viewer guards its side by skipping to the next IDR when its decoder queue backs up (GOP
catch-up bursts and a decoder that has not produced its first frame yet are exempt).

## 5. Clock sync and per-hop latency

Each link runs its own four-timestamp exchange (RFC 5905 s8) over JRT1 Ping/Pong: relay and device every second,
viewer and relay every 250 to 500 ms. The offset estimate takes the minimum-delay sample of the last 16, the
exchange with the least queueing and therefore the most symmetric, as in NTP's clock filter. Pong `t3` and its CRC
are stamped when the first byte is written, not when the pong was queued, so time spent behind a video frame is
not misread as network delay. No host needs a synchronized wall clock.

## 6. Vision path

Detectors are separate processes that emit one detection JSON per frame
([JRT1 Protocol]({{ '/JRT_PROTOCOL' | relative_url }}#objects)). `jrt-track` runs tracking-by-detection:
constant-velocity Kalman filters on box centre and size with noise scaled to the box height, Hungarian assignment
on 1 - IoU with a gate, class-aware by default. Tracks are confirmed after `min_hits` matches (only then do they
get an id) and coast on prediction for up to `max_misses` frames. Range is smoothed per track with a 1-Euro filter.

Objects are synchronized with video by arrival, not by frame id: the overlay shows the latest object list, so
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
| uplink | AU complete at `jrt-push` | received by the relay | relay clock sync with the device |
| downlink | received by the relay | received by the viewer | viewer clock sync with the relay |
| transport | AU complete at `jrt-push` | received by the viewer | uplink + downlink |
| decode (browser) | chunk handed to `VideoDecoder` | decoded frame out | `performance.now()` |
| pixel-to-pixel | frame handed to the encoder | decoded pixels read back | visual timestamp, one host |
| glass-to-glass | photons on the camera | pixels drawn in the viewer | visual timestamp on a monitor, filmed |

**The visual timestamp.** `include/jrt/stamp.hpp` and `web/stamp.js` (same algorithm, pinned to the same golden
pattern by tests) encode wall-clock milliseconds modulo 2^32 as 48 equal cells: start `1010`, 32 value bits, CRC-8,
stop `0101`, in a light quiet zone. The decoder finds the start pattern from run lengths, measures the whole
48-cell span for a precise cell width, samples cell centres, checks start/stop/CRC, and takes the majority over
image rows. It survives H.264 at a few Mbit/s, blur, noise and resampling; a camera exposure that straddles two
displayed values fails the CRC and is skipped, never misreported. Writer and reader compare wall clocks, so they
must be on the same host; any negative age marks the run invalid.

**Codec-only baseline.** `scripts/loopback_bench.sh` measures pixel-to-pixel through the toolkit (B) and through the
same encoder and decoder joined directly by a pipe (B0). B - B0 is what the toolkit adds; the absolute B number
is dominated by the ffmpeg command-line decoder.

**Glass-to-glass with a real camera.**

1. On the viewing machine, open `stamp.html` from the relay full screen.
2. Point the Jetson camera at that monitor: head-on, stamp filling most of the frame, in focus, exposure short
   enough that the bars are crisp (a 60 Hz monitor changes value every 16.7 ms).
3. Open the viewer on the same machine with `/?measure` (or press `M`). The HUD's `glass2glass` line is the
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
| transport, encoder output to subscriber | 0.08 | 0.92 | 1.05 |
| pixel-to-pixel through the toolkit (ffmpeg decode) | 71 | 74 | 75 |
| same encoder and decoder joined by a pipe (baseline) | 71 | 73 | 75 |
| added by the toolkit path (B - B0, 1 ms stamp resolution) | 0 | | |
| pixel-to-pixel in headless Chrome (WebCodecs, six runs) | 9 to 11 | 15 to 20 | |

Slow-viewer isolation, two subscribers at once, one reading at most 20 of 30 fps with a 64 KiB receive buffer:
the normal viewer got 901 frames with 0 discontinuities (transport p50 0.08 ms); the slow one got 601 frames,
20 discontinuities and a bounded downlink of p50 293 / p95 802 / p99 958 ms, with 295 frames dropped for it alone.

IDR frames are 1 in 15 here and about 50x the size of a P-frame (169 KB vs 3.4 KB, `ffprobe`), consistent with an
uplink p50 that stays flat while p95 jumps.

### Delivery paths compared

One stream, 960x540 @ 30 fps, libx264 `ultrafast`, IDR every 15 frames (0.5 s), relay and Chrome on the same
Apple M1 laptop (macOS 27), the viewer switched between paths (keys 1 to 4) with the synthetic camera's visual
timestamp read from every presented frame (2026-12-05):

| glass-to-glass, ms | p50 | p95 | what sets it |
|---|---|---|---|
| WebCodecs over WebSocket | 12 | 16 | decode; nothing is buffered |
| MSE over WebSocket (fragment per frame) | 71 | 93 | the `<video>` element's minimum buffer (the live-edge controller keeps it near 80 ms) |
| LL-HLS (hls.js, 200 ms parts, part hold-back 600 ms) | 673 | 692 | three parts behind the live edge, as the spec's hold-back asks |
| DASH (dash.js, 1 s segments, 2 s live delay) | 2005 | 2112 | whole segments plus the configured delay |

The viewer's "behind live" figure (relay clock now minus the capture time carried in the media: `prft`,
PROGRAM-DATE-TIME, `availabilityStartTime`) agreed with the visual stamp within a few ms on every path, so the
browser can report its real latency without a camera on any of them. The pane was in the background for these
runs, which throttles `requestVideoFrameCallback`: the `<video>` rows are 27 to 35 samples each, the WebCodecs row
300. Reproduce: `CAMERAS=1 make demo`, open `/?measure` and press 1 to 4.

### WebRTC, and what packet loss costs

Same laptop, 1280x720 at 30 fps, 4 Mbit/s, IDR every 15 frames, headless Chrome 158, 25 s per row
(2026-12-05). I had the relay throw away a share of its WebRTC packets (`--webrtc-drop PCT`, random, first sends
only) and read the visual timestamp off every frame Chrome showed:

| packets lost | shown fps | glass-to-glass p50 | p95 | asked again (NACK) / resent | PLI | freezes |
|---|---|---|---|---|---|---|
| 0 % | 30 | 16 | 25 | 0 / 0 | 0 | 0 |
| 2 % | 29 | 14 | 33 | 285 / 285 of 13,163 | 0 | 0 |
| 5 % | 29 | 14 | 34 | 636 / 636 | 0 | 0 |
| 10 % | 27 | 14 | 46 | 1,308 / 1,308 | 0 | 0 |
| 20 % | 24 | 22 | 49 | 2,579 / 2,579 | 0 | 0 |
| WebCodecs over WebSocket, no loss, for comparison | 30 | 11 | 17 | | | |

With no loss, WebRTC is about 5 ms slower than WebCodecs here. That's Chrome's receive path; its jitter buffer
sat at 0-1 ms, which is what the playout-delay extension asks for. With loss, every missing packet was requested
once and resent from the relay's history, no frame had to be given up (0 PLI), and the median didn't move until
20 %. The tail grows because a frame has to wait for its missing piece.

Don't read too much into it. The loss is simulated inside the relay on loopback, so a resend arrives in well under
a millisecond and never gets lost itself. On a real network each repair costs about a round trip, so add the RTT
to the p95, and a burst longer than the 1,024-packet history ends in a PLI and a skip to the next keyframe. I also
haven't measured the comparison that matters most: the WebSocket paths over the same lossy link, where TCP stops
everything until its own retransmit lands. That needs real loss on the wire (`tc netem` on Linux), which I can't
do on this Mac. To try it yourself: `RELAY_ARGS="--webrtc-drop 5" make demo`, open `/?measure&mode=webrtc`, and
watch `/api/webrtc`.

### Many cameras through one relay

`jrt-load` replays a 1280x720 @ 30 fps clip (libx264 `veryfast`, IDR every 30 frames) as N cameras at independent
phases, with K JRT1 viewers per camera; the relay packages every stream for LL-HLS/DASH and records every stream.
Same M1 laptop, load generator and relay on the same 8 cores, 20 s per run (`make scale`):

| cameras x viewers | in / out frames/s | relay CPU (one core) | relay RSS | end-to-end p50 / p99 / max | gaps, drops | recorded |
|---|---|---|---|---|---|---|
| 80 x 2 | 2,400 / 4,800 | 12 % | 105 MB | 0.09 / 0.56 / 2.3 ms | 0, 0 | 1,303 segments, 0 dropped |
| 250 x 4 | 7,500 / 30,000 | 41 % | 295 MB | 0.07 / 2.6 / 12 ms | 0, 0 | 4,107 segments, 0 dropped |

End-to-end is publisher write to subscriber read through the relay, measured on one clock in one process.
Per-stream memory is bounded by configuration: the GOP cache (`--gop-cache-kb`) and the live window of CMAF
segments (`--window`). The
relay is a single loop on one core. If you need more than that, run more relays (streams don't depend on each
other) instead of adding threads.

I haven't run this on the Jetson yet. To get those numbers:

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

## 9. Many streams, six ways to watch

Every camera publishes under a name (`jrt-push --stream cam1`; the first frame on the connection is `Open`, see
[JRT1 Protocol]({{ '/JRT_PROTOCOL' | relative_url }}#streams)). A stream exists while it has a publisher or a viewer
and is collected 60 s after both are gone; a reconnecting camera replaces its own stale connection. Each stream has
its own GOP cache, packager, viewers and statistics, and `/api/streams` lists them all.

| path | URL | latency | use it for |
|---|---|---|---|
| WebCodecs | `/ws?s=cam1` | ~10 ms + network | operators, teleoperation, anything interactive |
| WebRTC | `POST /whep/cam1` (SDP), then SRTP on UDP 8189 | ~15 ms + network | links that lose packets (Wi-Fi, cellular, long haul); any WHEP player |
| MSE | `/ws?s=cam1&fmt=cmaf` | ~70 ms + network | browsers without WebCodecs (older Safari, some embedded webviews) |
| LL-HLS | `/live/cam1/index.m3u8` | ~0.7 s | many viewers, CDNs, native players (Safari, iOS, tvOS, Android ExoPlayer) |
| DASH | `/live/cam1/manifest.mpd` | ~2 s | DASH-only players, smart TVs |
| recordings | `/rec/cam1/index.m3u8?from=&to=` | n/a | review, incident export |

The viewer (`/?s=cam1`, keys 1 to 6) plays any of them and reports the same "behind live" measure on all, with
the browser's clock synced to the relay through `/time`. `wall.html` shows every live stream as a WebCodecs tile.

### WebRTC (WHEP)

The WebSocket paths run over TCP, and on TCP one lost packet holds up everything after it until the retransmit
arrives. WebRTC sends the same H.264 as SRTP over UDP. A lost packet gets asked for again (NACK) while newer ones
keep coming, and if a hole can't be fixed the browser asks for a keyframe (PLI). I implemented only what a
send-only server needs, about 1,600 lines in `webrtc.hpp`, `webrtc_crypto.hpp` and `webrtc_hub.hpp`.

Signalling is plain WHEP. `POST /whep/cam1` with an SDP offer gets back a 201, the answer, and a `Location` to
`DELETE` when you leave, so any WHEP player should work. With `--token`, send `Authorization: Bearer SECRET` (or
`?t=`).

The relay is ICE-lite. It answers the browser's STUN checks (checking MESSAGE-INTEGRITY, adding FINGERPRINT) but
never sends its own, so the answer has a single host candidate and there's no trickle. That candidate is whatever
address the WHEP request came in on. Behind a 1:1 NAT, set `--webrtc-ip PUBLIC_IP`.

All viewers share one UDP port (`--webrtc 0.0.0.0:8189`). The first byte of a datagram says whether it's STUN,
DTLS or SRTP (RFC 7983). STUN carries the ICE username, which identifies the session; after that, packets are
matched by source address, and a new address after NAT rebinding just moves the session.

For encryption the relay is a DTLS 1.2 server with a self-signed P-256 certificate made at startup. If the
browser's certificate doesn't match the fingerprint in its offer, the session is dropped before any video goes
out. The SRTP and SRTCP layer (AES-128 counter mode, HMAC-SHA1-80) is written here on top of OpenSSL's AES and
HMAC, and checked against the RFC 3711 test vectors and against an independent implementation.

Packets are single NAL or FU-A (RFC 6184), at most 1,160 bytes, with the playout-delay extension set to zero so
the browser doesn't add buffering, plus a sender report every second. RTP timestamps start from the capture wall
clock (ms x 90, mod 2^32), which lets the viewer get each frame's capture time from `rtpTimestamp`.

For loss, the relay keeps the last 1,024 packets it sent to each viewer and answers NACKs from that, with the
original sequence numbers. After a PLI that viewer gets nothing until the next IDR, same as every other path.

What I left out: congestion control (the relay doesn't control the encoder, so it can't lower the bitrate; if the
link is narrower than the stream, the viewer loses packets until it switches paths), TURN and full ICE (the UDP
port has to be reachable, so viewers behind firewalls that block UDP can't use this), RTX, FEC, audio, HEVC and
IPv6. Objects aren't drawn on this path yet; they still come over the WebSocket.

```bash
curl -si -X POST -H 'Content-Type: application/sdp' --data-binary @offer.sdp http://relay:8080/whep/cam1
curl -s http://relay:8080/api/webrtc     # per viewer: packets, NACKs, resends, PLIs, reported loss and jitter
```

## 10. CMAF packaging: LL-HLS and DASH from one encode

The packager (`include/jrt/cmaf.hpp`) turns each stream's access units into CMAF objects once, and both manifests
point at them:

- Parts (LL-HLS `EXT-X-PART`): fragments of at most `--part-ms` (200 ms). A part closes as soon as the next
  frame would not fit, so it is published one frame earlier than a close-when-overfull rule would allow. Every part
  carries a `prft` box with the capture wall clock.
- Segments: the parts from one IDR to the first IDR at or after `--segment-ms` (1 s), so every segment starts
  independently decodable; `--window` (6) of them stay listed, the last two with their parts.
- Blocking reload. `index.m3u8?_HLS_msn=N&_HLS_part=P` and requests for the preload-hinted part or an
  in-progress segment are parked in the event loop and answered the moment the part closes (or with 503/404 at a
  deadline). A player therefore learns of a new part within a millisecond of it existing, without polling.
- DASH uses the same segments: a dynamic MPD with a `SegmentTimeline`, `UTCTiming` pointing at `/time`, and an
  `availabilityStartTime` equal to the capture wall clock of media time 0, so a DASH player's latency is measured
  against the camera, not against the relay.
- Timeline. Frames arrive stamped with their arrival time at `jrt-push`, which jitters (an encoder that emits
  two frames 1 ms apart, then none for 65 ms). Each sample is instead placed one frame period after the last (from
  the SPS VUI timing, else the median of recent intervals snapped to a standard rate). Arrival time is only used
  to notice drift: the timeline's offset from it is the lower envelope of the last 32 arrivals (delay is
  one-sided, so the least-queued frames define it, as in NTP's minimum-delay filter), the offset after a 16-frame
  warm-up is the reference, and only drift beyond an eighth of a period from that reference is corrected, an
  eighth at a time. A camera at its declared rate gets durations of exactly one period (every one of 1,020 live
  samples across three cameras in a test run), a 29.97 camera declaring 30 or a dropped frame is followed with
  slightly longer or shorter samples, and a burst of drops keeps its slots. The first version stamped arrival
  times directly and ffmpeg, which plays on a 1/fps grid, reported non-monotonic timestamps on about one live run
  in six; with the envelope, 30 of 30 runs of the live check were clean.
- Discontinuities. A gap over `max_gap_s` (2 s), a clock that steps backwards, or a new SPS (resolution,
  profile) ends the segment and starts the next with `EXT-X-DISCONTINUITY`, a new `EXT-X-MAP` when the init
  changed, and a new DASH Period, which is how HLS and DASH tell a player to continue across a camera restart
rather than stall on it.

`jrt-mux` exposes the same writer on files, and `scripts/cmaf_check.sh` (ctest `cmaf`) requires that ffmpeg decodes
its output bit-identically to the elementary stream, per frame and per GOP, Baseline and High profile.

## 11. Recording

`jrt-relay --record DIR` writes every closed segment of every stream, unchanged, as

```
DIR/<stream>/init_<crc32>.mp4
DIR/<stream>/<YYYY-MM-DD>/<start_ms>_<duration_ms>_<crc32>.m4s
```

The file name is the index: start time, duration and the init segment it decodes with. A restarted relay rebuilds
its index by listing the directory, and any tool can find footage with `ls`. Files are written to a temporary name
and renamed, so a reader never sees half a segment; `--record-fsync` adds `fdatasync` per segment.

**Threads.** The network loop never touches the disk. It offers each segment to a bounded lock-free MPSC queue
(`include/jrt/mpsc.hpp`, Vyukov's sequence-numbered ring; the consumer sleeps on a C++20 atomic wait); if the queue
or the bytes in flight are over their limits, the segment is dropped and counted, never waited for. One writer
thread writes, updates the index under a `shared_mutex` (the loop reads it for every playback request), and
enforces retention: oldest first across all streams, by total size (`--record-gb`) and age (`--record-hours`).
Playback reads go to `--io-threads` reader threads; results come back on a second queue followed by a wake-up of
the loop's poller. `std::jthread` and `stop_token` make shutdown a join. `make tsan` (and a CI job) runs every test under
ThreadSanitizer, including the live relay check with recording on.

**Playback.** `/api/recordings` lists the recorded spans per stream; `/rec/<stream>/index.m3u8?from=MS&to=MS` is
an HLS VOD playlist over a time window (with `PROGRAM-DATE-TIME`, discontinuities at gaps and init changes), and
the viewer's key 5 shows a clickable timeline.

## 12. Running it

### Ports

| port | proto | who | purpose |
|---|---|---|---|
| 5600 | UDP, loopback | encoder to `jrt-push` | RTP/H.264 |
| 5601 | UDP, loopback | `jrt-track` to `jrt-push` | object JSON |
| 5602 | UDP, loopback | detector to `jrt-track` | detection JSON |
| 7000 | TCP | `jrt-push` to relay | ingest, any number of named streams (`--max-streams`, 256) |
| 7001 | TCP | subscribers | JRT1 subscribers (`jrt-sub`, chained relays) |
| 8080 | TCP | browsers, players | viewer, `/ws`, `/live/<stream>/…` (LL-HLS, DASH), `/rec/<stream>/…`, `/whep/<stream>`, `/api/streams`, `/api/recordings`, `/api/webrtc`, `/time` |
| 8189 | UDP | browsers | every WebRTC viewer: ICE checks, DTLS, SRTP (`--webrtc ADDR`, or `off`) |
| 554 | TCP, outbound | `jrt-push` to IP cameras | RTSP with RTP interleaved on the same connection |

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

### IP cameras over RTSP

```bash
jrt-push --in 'rtsp://user:pass@192.168.1.64:554/Streaming/Channels/101' --stream gate --relay relay:7000
```

`jrt-push` does DESCRIBE, SETUP and PLAY itself and gets RTP interleaved on the RTSP connection. One TCP socket
gets through NAT and firewalls, and lost packets turn into delay instead of broken pictures. After that it's like
any other stream: same depacketizer, same uplink queue, same relay.

Things I had to handle because cameras do them:

- Digest auth (MD5, with or without `qop=auth`) and Basic. The username and password come out of the URL before
  anything is sent or logged, and a wrong password gets a clear error.
- Cameras that only put SPS/PPS in the SDP (`sprop-parameter-sets`). `jrt-push` puts them in front of every IDR
  that's missing them, so viewers can start at any keyframe and the packager has what it needs.
- Session timeouts. It sends a keep-alive at half the timeout (GET_PARAMETER if the camera supports it, OPTIONS
  if not), and copes with media arriving before the PLAY response.
- Cameras that stop sending but leave the socket open. After `--stall-s` (5 s) with no video it tears the session
  down and reconnects, backing off from 0.5 s to 8 s.
- Sources that restart. A new SSRC, or two packets in a row far behind the expected sequence number, counts as a
  restart (RFC 3550 A.1) instead of reordering. Before I fixed this, a camera reboot or an encoder respawn looked
  like 65,000 lost packets and nothing got forwarded again, on RTSP and on the plain RTP path.
- Losing the first packets of a stream. There's no earlier sequence number to show the gap, so the first access
  unit is only trusted if it starts with an AUD or SPS; otherwise it's dropped as damaged and the viewer starts at
  the next keyframe. A sanitizer run in CI caught this: under load, ffmpeg's first packets were lost and the first
  LL-HLS segment began with half a frame.
- Parameter sets sent as an access unit of their own (marker bit after the PPS). Forwarded alone they were a
  frame with no picture, which became an empty sample, and ffmpeg refused the segment. `jrt-push` now holds them
  and puts them in front of the next picture.
- RTCP sender reports, which give the camera's wall clock for an RTP timestamp. These are parsed and logged.

Not supported: RTP over UDP, RTSP over HTTP, audio (ignored), HEVC, ONVIF discovery (you give it the URL). So far
it has only talked to a stand-in camera I wrote for the test (`scripts/rtsp_test_camera.py`, fed by ffmpeg), not
to a real camera or another RTSP server. That's where I expect the vendor quirks to show up.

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

- Browsers only expose WebCodecs in a secure context, meaning https or localhost. From another machine use
  `ssh -L 8080:localhost:8080 <relay-host>` and open `http://localhost:8080/`, or put a TLS reverse proxy (Caddy,
  nginx; WebSocket upgrade allowed) in front of the relay.
- Without `--token` anyone who can reach the ports can publish or watch; the relay says so at startup. With
  `--token`, ingest and TCP subscribers send it in their `Open` frame, and every HTTP route (WebSocket, playlists,
  segments, recordings, API) requires `?t=SECRET` or the cookie `jrt_t`, which the viewer sets from `/?t=SECRET`
  so that players' follow-up requests carry it. The token is compared in constant time but travels in clear text
  without TLS. Media routes send CORS headers so players on other origins can fetch them.
- WebRTC video is always encrypted, but the encryption is only as trustworthy as the WHEP request that carried the
  certificate fingerprints. Over plain http, someone in the middle could swap them. Put `/whep` behind the TLS
  proxy; the UDP port can stay direct. Browsers allow WebRTC on plain http, so this path also works where WebCodecs
  doesn't.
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
| WebRTC (key 6) stays on "connecting" | UDP 8189 not reachable from the viewer, or the answer offered an address the viewer cannot route to: `--webrtc-ip`. `/api/webrtc` shows the session with `connected: false` |
| `/whep` answers 501 | built without OpenSSL (the CMake log says "WebRTC egress: off"), or `--webrtc off` |
| RTSP: "refused the user or password" | the URL's credentials. They are used as written (no percent-decoding); the last `@` separates them from the host, so a password may contain `@` |
| RTSP: reconnects every few seconds | `no video for N s` in the log: the camera stalls or the stream is on-demand; raise `--stall-s` |
| `glass2glass` shows no reads | stamp not in frame, too small (cells under ~3 px), or blurred: fill more of the frame, focus, shorten exposure |
| element or property rejected by `gst-launch` | a different L4T version: `gst-inspect-1.0 nvv4l2h264enc` lists what it accepts |

## 13. Invariants

Rules for changing this example, on top of [CONTRIBUTING](https://github.com/silicondoritos/jetson-rt-stack/blob/main/CONTRIBUTING.md):

- Don't make up results. Any number, "builds" or "passes" comes from a run you actually did, with the command
  next to it. "Works on the Jetson" means `scripts/jetson_verify.sh` exited 0 or there's a `make device` log from
  a real board. Exit 2 from the verify script means blocked, not passed.
- Nothing downstream is allowed to stall the camera or encoder. The encoder hands off over UDP, and every queue
  between it and a viewer is bounded and drops to the next IDR. An unbounded buffer, a blocking write on the
  capture path, or a kernel buffer the policy can't see is a bug.
- The drop policy: never drop a frame that's partly written; after a drop only an IDR gets in, marked `Discont`;
  one slow viewer never affects another. `tests/test_queue.cpp` and scenario C of `scripts/loopback_bench.sh`
  check this.
- No new third-party dependencies in the library or apps without talking about it first. OpenSSL is the one
  exception: it's optional and only used in `src/webrtc_crypto.cpp`, because DTLS is not something to write by
  hand, and everything else has to keep building without it.
- If the wire format changes, bump the JRT1 version byte and update the protocol page, `web/wire.js` and
  `tests/test_wire.cpp` together. The visual timestamp layout is shared by C++ and JS and pinned by a golden test
  on both sides.
- Version and git revision come from CMake, never hardcoded.

## 14. Alternatives considered

**Only WebRTC.** It's the standard answer for video in a browser, and since §9 the relay does the part that matters
for watching: UDP with NACK instead of TCP's head-of-line blocking. I kept it as one path out of six because the
rest of WebRTC is where the cost is. Congestion control needs control of the encoder, and viewers behind
UDP-blocking firewalls need TURN. Neither helps on the networks most setups actually have (LAN, wired, VPN), where
TCP and WebSocket with keyframe dropping are faster, go through any proxy, and are much easier to debug. If you
need those missing parts, use a real SFU library (libdatachannel, Pion, mediasoup). WebTransport (QUIC, one stream
per GOP so a loss only holds up its own GOP) would handle loss the same way without ICE, DTLS or SDP.

**SRT or RIST.** Both are good for getting video from a device to a relay over the internet (retransmits with a
latency budget) and could replace the TCP uplink. Browsers can't play them, so they wouldn't change the viewer side.

**Drawing boxes into the video.** Simpler and exact to the frame, but it costs bitrate on sharp edges, you can't
turn it off, and the drawing has to happen on the device.

**A thread per connection.** Not needed at these rates. One event loop handled 250 cameras and 1,000 viewers on
under half a core (§8), with no locks on the network path and behaviour that's the same on every test run.
Threads are only used where a syscall can block for an unknown time, which means disk (§11).

**An existing media server (MediaMTX, Wowza, nginx-rtmp).** They support more protocols. This relay is small
enough to read in an afternoon, measures every hop it adds, guarantees a slow viewer only hurts itself, and serves
all six paths from one ingest. If you need more viewers, put a CDN in front of the LL-HLS output.
