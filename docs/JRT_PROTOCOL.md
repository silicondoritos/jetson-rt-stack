---
title: JRT1 Protocol
layout: default
nav_order: 28.6
description: "Wire format of the edge streaming example: the 40-byte JRT1 header, named streams, clock-sync ping/pong, the WebSocket mapping (raw access units or CMAF fragments), and the meta/stats/detections/objects JSON messages."
---

# JRT1 protocol

One framing for every hop: device → relay (TCP), relay → subscriber (TCP), relay → browser (one WebSocket binary
message per frame). Version 1. Implementations in [examples/jrt_toolkit](https://github.com/silicondoritos/jetson-rt-stack/tree/main/examples/jrt_toolkit): `include/jrt/wire.hpp` (C++), `web/wire.js` (browser). Architecture and measurements: [Edge Streaming + Tracking]({{ '/JRT_TOOLKIT' | relative_url }}).

## Header (40 bytes, big-endian)

| offset | size | field | notes |
|---|---|---|---|
| 0 | 4 | magic | `JRT1` = 0x4A525431 |
| 4 | 1 | version | 1 |
| 5 | 1 | type | see below |
| 6 | 2 | flags | bit 0 `Key` (IDR), 1 `Config` (SPS+PPS present), 2 `Discont` (frames dropped before this one), 3 `Catchup` (replayed from the GOP cache: decode, don't render) |
| 8 | 4 | seq | sender sequence number; video: one per access unit |
| 12 | 4 | len | payload bytes, at most 16 MiB |
| 16 | 8 | src_ns | sender `CLOCK_MONOTONIC` when the frame left the encoder (video) |
| 24 | 8 | relay_ns | relay `CLOCK_MONOTONIC` on receipt; 0 from the sender |
| 32 | 4 | uplink_us | relay's estimate of the sender → relay one-way delay, µs; -1 unknown |
| 36 | 4 | crc | CRC-32 (IEEE) of the payload only, so the relay can stamp header fields without re-hashing |

A reader that sees a bad magic, version, type or size closes the connection; over a byte stream there is no
resynchronization.

## Types

| type | name | payload |
|---|---|---|
| 1 | Video | one H.264 access unit, Annex-B with 4-byte start codes. IDR AUs carry SPS + PPS in-band |
| 2 | Meta | UTF-8 JSON: `{"codec":"avc1.42C01F","source":"cam-1","toolkit":"0.1.0"}` |
| 3 | Ping | 28 bytes: `id` u32, `t1` i64, `t2` i64, `t3` i64 (requester fills id, t1) |
| 4 | Pong | the Ping payload with `t2` (receive) and `t3` (transmit) filled by the responder |
| 5 | Hello | legacy greeting: the shared token, UTF-8, for the default stream `live` |
| 6 | Stats | relay → subscriber UTF-8 JSON (below), about once a second, coalesced |
| 7 | Objects | UTF-8 JSON object list (below), coalesced (latest wins) |
| 8 | Open | first frame on a connection: UTF-8 JSON `{"stream":"cam1","token":"SECRET"}` (below) |
| 9 | Cmaf | relay → WebSocket viewer with `fmt=cmaf`: one video frame as a CMAF fragment (below) |

`codec` is `avc1.PPCCLL` from the SPS (profile_idc, constraint flags, level_idc), the form WebCodecs expects.

## Streams

A relay carries many streams, named by 1 to 64 characters of `[A-Za-z0-9_-]` (names become URL and file-name
segments). The first frame on a publisher or subscriber connection is `Open`; a publisher creates the stream, a
subscriber joins it (and waits for its first frame if nobody publishes it yet). A new publisher for a stream that
already has one replaces it (a camera that reconnects before its old connection has timed out takes its stream
back at once). Without `Open`, a connection gets the stream `live`: a `Hello` (token) or, with no `--token`,
no greeting at all keeps 0.x clients working unchanged. A wrong token or invalid name closes the connection.

## Clock sync

Requester sends Ping with `t1 = now`; responder replies Pong with `t2` = receive time and `t3` = transmit time
(stamped when the first byte is written). With `t4` = requester receive time:

```
offset = ((t2 - t1) + (t3 - t4)) / 2      remote minus local
delay  = (t4 - t1) - (t3 - t2)
```

Keep the minimum-delay sample of a sliding window (16 here). The relay pings the device; subscribers ping the
relay.

## WebSocket mapping

`GET /ws?s=STREAM` upgrades (RFC 6455); `s` defaults to `live`. Each JRT1 frame is one binary message, server →
client unmasked. Clients send Ping frames (masked, as RFC 6455 requires) and receive Pongs. With `--token`, the
token goes in the query string, `t=SECRET`, or in the cookie `jrt_t`, since browsers cannot set headers on a
WebSocket. Fragmented client messages are rejected.

`fmt=cmaf` replaces every `Video` frame with a `Cmaf` frame carrying the same picture packaged for Media Source
Extensions: a `prft` box (the capture wall clock, NTP format), then `moof` + `mdat` with one AVCC sample. Frames
with the `Key` flag carry the init segment (`ftyp` + `moov`) first, so every IDR is a complete starting point and a
`SourceBuffer` in `sequence` mode can append any key frame and what follows it. Header fields (`seq`, `src_ns`,
`relay_ns`, `uplink_us`, flags) are those of the original video frame; Meta, Stats, Objects and Pong are unchanged.

## Stats (relay → subscriber)

```json
{"relay":"0.1.0+abc123",
 "ingest":{"connected":true,"fps":30.0,"kbps":3590,"frames":922,"keys":62,"rtt_ms":0.02,
           "uplink_ms":{"n":512,"min":0.03,"p50":0.06,"p95":0.88,"p99":1.0,"max":1.2,"mean":0.12}},
 "viewers":2,
 "you":{"queued_kb":0.0,"dropped":0,"congestions":0,"sent_mb":13.2}}
```

## Objects

**Detections** (any detector → `jrt-track`, one UDP datagram per frame, image pixels):

```json
{"t_ns":123456789,"w":1920,"h":1080,
 "dets":[{"box":[x0,y0,x1,y1],"score":0.91,"cls":0,"dist_m":4.2}]}
```

`t_ns` is the detector's monotonic capture time; `jrt-track` uses its differences as the tracker's dt. `dist_m`
is optional. Boxes must have `x1 > x0` and `y1 > y0`; at most 512 detections.

**Objects** (`jrt-track` → `jrt-push --objects` → relay → viewers), boxes normalized to [0,1]:

```json
{"t_ns":123456789,"w":1920,"h":1080,
 "objects":[{"id":7,"cls":0,"label":"person","score":0.91,"box":[0.10,0.20,0.30,0.60],
             "vx":0.05,"vy":0.0,"coast":false,"dist_m":4.2}]}
```

`id` is stable per tracked object, `vx`/`vy` are image widths/heights per second, `coast` means no detection
matched this frame and the box is the tracker's prediction. `jrt-push` validates the JSON and caps it at 32 KiB.

## Versioning

Any change to the header or to a payload's binary layout bumps the version byte and updates this page,
`web/wire.js` and `tests/test_wire.cpp` together. JSON payloads may gain fields without a version bump; readers
ignore unknown fields.
