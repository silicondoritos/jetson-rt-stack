---
title: WildGuard (events, questions, LoRa)
layout: default
nav_order: 28.6
description: "examples/wildguard: tracked objects become events in SQLite; questions answered by query tools with computed numbers; alerts double-checked by a VLM on live frames; alerts and answers over LoRa inside the duty cycle."
---

# WildGuard: events, questions and LoRa alerts (`examples/wildguard`)

WildGuard sits after the tracker of [Edge Streaming + Tracking]({{ '/JRT_TOOLKIT' | relative_url }}). Cameras
at a fence, a gate or a waterhole already produce tracked objects; WildGuard keeps what happened as events in a
local database, answers questions about them, has a vision-language model confirm alerts before they go out, and
sends alerts and answers over LoRa where there is no other network. The core is the Python standard library;
every model stage is optional and speaks the OpenAI-compatible API.

* TOC
{:toc}

## 1. Pipeline

```
detector (Metis YOLO / TensorRT / any) --dets--> jrt-track --objects (UDP JSON)--> wildguard run
                                                                                   |
   EventBuilder: per (camera, track, zone) visit, rules, alerts  <-----------------+
        |  promoted / alert / closed
        v
   Store: SQLite WAL, events + FTS5 + vectors  <---- tools <---- ask / HTTP API <---- LLM (optional)
        ^ verdict + caption    ^ text / image vectors      \---- rule parser (always)
        |                      +-- Embedder: event text -> embedding model (retries, idle sweep)
        |                      +-- Crops: each new object's box from the live edge -> NV-CLIP-style model
        |
   AlertGate: merge per object (1.5 s), cooldown per (camera, zone, class)
        |                    \--> Verifier: 4 frames at 4 fps from jrt-relay LL-HLS, box drawn -> VLM
        v
   Radio: severity-first queue, Semtech airtime, sliding 1 % duty cycle -> Meshtastic | raw LoRa | UDP sim
```

One thread owns event state and decides what to send. The verifier, the text embedder and the image embedder
are worker threads behind bounded queues; their results come back over a queue the main loop drains or go
straight to the store, so a slow or absent model never stalls ingest.

## 2. Events

A **visit** is one tracked object (camera, track id) inside one zone, from when it is first seen there until it
has been gone for `close_after_s` (2 s). Every camera has an implicit zone `frame`, so counting works without
drawing anything. Zones are polygons in normalized image coordinates, tested against the object's **ground
point** (bottom centre of its box), because zones are drawn on the ground. Visits shorter than `min_visit_s`, or
with fewer than three real detections, are noise and never stored. Coasted (predicted) frames extend a visit but
do not count as detections.

| rule | fires when | severity |
|---|---|---|
| `restricted` | an alert class (person, vehicle) is in a zone marked restricted | 2 |
| `line:<name>` | the ground point crosses a line (segment test, touching does not count) | 3 |
| `crawl` | a person's box is wider than tall (`crawl_aspect` 1.3, in pixels) in half its frames, 10+ frames | 3 |
| `night` | an alert class is in view inside the night window (per camera, `night_alert`) | 2 |
| `loiter` | one zone visit lasts `loiter_s` | 1 |

A line with `alert = false` is a counting line: crossings are recorded (`crossed:gate`) and queryable, nothing
is sent. Detector labels map to site classes (COCO `car`, `truck` to `vehicle`; `dog`, `elephant` to `wildlife`;
your own model's labels in `[classes]`); trackers that send class ids without a labels file are mapped through
COCO-80.

## 3. Store

One SQLite file in WAL mode: the service writes, `wildguard ask` or the `sqlite3` shell can read at the same time.
A row is inserted when a visit is promoted, updated on alerts and verdicts, finalized when it closes; rows left
open by a crash are closed on the next start. The `text` column is what a person would say about the event
("person crawling in view on c2, for 40 seconds, at night, crossed wire, ..., carrying a long object") and is
indexed by FTS5 (porter stemming) through triggers. The `clip` column is the recorded range as an HLS VOD
playlist on the relay (`/rec/<camera>/index.m3u8?from=&to=`, 5 s of padding), playable when the relay records.

Vectors sit in an `embeddings` table keyed by (event, model), so a text model and an image model can both index
an event, and switching models never mixes vectors. Each text vector stores the crc32 of the text it was made
from: when a caption arrives later, the row is stale and is embedded again. For search, each model's vectors
are also held in memory (loaded once, updated on every write): float16 rows scored in float32 blocks with numpy
when it is installed (JetPack ships it), plain `array` rows otherwise. The core stays standard-library.

## 4. Questions

Seven tools, each a parameterized SQL query: `count`, `compare`, `busiest_hours`, `list_events`, `search`,
`anomalies`, `status`. Filters: period, cameras, zones, classes, detector labels, flags. Two ways in:

- **Rule parser** (always there, ~1 ms): time phrases (today, last night, this week vs last week, last 3 hours,
  between 10pm and 4am, since 18:00), camera and zone names however they are spelled ("sector 4", "camera 2"),
  "fence"/"perimeter" for perimeter zones, subjects ("trucks" is a detector label, "vehicles" a class), and
  flags ("crawling", "crossed the gate" when a line is named gate).
- **LLM** (optional): gets the tool schemas, the site's camera and zone names, and the local time; it plans tool
  calls (up to three rounds) and words the answer. Then the **grounding check**: every number in its prose must
  appear in the tool results (times are given to it as local clock strings so it never converts epochs). One
  invented number and the templated answer is returned instead, with the model's text kept for inspection. If
  the model calls no tool, or the endpoint is down, the rule parser answers.

What is counted are **sightings** (visits), not individuals: there is no re-identification. Over several zones an
object present in two at once is counted once. Visits the verifier rejected are excluded, and the answer says
how many were.

**Is it a real change?** `compare` reports the exact conditional binomial test for two Poisson counts (given
a+b sightings, how likely is a split this uneven if the rate did not change). In the demo, 88 against 67 is
+31 % with p = 0.11, so the answer says "within normal variation" and the radio line ends in `ns`. Small counts
swing a lot; percentages alone mislead.

**Unusual** (`anomalies`): sightings per camera and class per hour, against the same hour of the week over up to
eight previous weeks once there are three weeks of history (so workday traffic is normal on workdays), the same
hour of day over up to 28 days with three days or more, and nothing before that. An hour is unusual when its
count is at least 3 and its Poisson tail probability is below 1e-3. Also reported: a class seen on a camera for
the first time.

**Search**: up to three ranked lists over the events the filters leave (time, camera, zone, class), fused by
reciprocal rank:

1. *Words* (always): the question is reduced to terms, expanded by a small concept table ("suspicious" means
   crawl, loiter, restricted, night, crossed; "poacher" means person at night, crawling, restricted; "pickup"
   means vehicle) and ranked by BM25, keeping hits within half the best score.
2. *Text vectors* (`[models.embed]`, e.g. NVIDIA `llama-3.2-nv-embedqa-1b-v2`): the event text as a passage, the
   question as a query; catches paraphrase the concept table misses. `dimensions` asks a Matryoshka model for
   shorter vectors (less memory, the same ranking for this kind of text).
3. *Image vectors* (`[models.clip]`, e.g. NV-CLIP): when an object is first established, its crop is pulled from
   the relay's live edge and embedded; the question is embedded by the same model's text side ("a photo of a
   white pickup"). This finds colour, vehicle type and what someone carries on objects **no VLM ever looked
   at**. The crop is the union of the object's boxes over the last `lag_s` (3 s) plus a margin, because the live
   edge trails the tracker by a segment or so and a crop of the latest box alone missed moving objects in the
   end-to-end test. A zone-filtered search maps each zone visit to its object's crop.

Without image vectors, attributes a COCO detector cannot output become searchable only once the verifier's
caption is stored with the event.

The text embedder never loses work: a batch that fails is retried with backoff (2 s doubling to 60 s); a batch
the server refuses outright (HTTP 4xx) is split to find the one event it refuses, which is then left out; when
the queue has been idle for `backfill_idle_s`, the worker sweeps the store for closed events with no vector or a
changed text and embeds them back to back. A fresh install of the embedding model on an old store therefore
catches up by itself (`wildguard reindex` does the same offline). Image crops can only be taken while the object
is in view: a crop that is dropped (queue full, model down after three tries) is counted in `/api/status`, not
retried.

## 5. Verification

The always-on path is cheap: the detector on the accelerator, the tracker and the rules on the CPU. When a rule
fires, the verifier pulls a one-second clip from the camera's **live edge on jrt-relay** (LL-HLS, four frames at
4 fps, the tracked box drawn in red, sending the relay token as a cookie) and asks a VLM for JSON: confirmed,
what, a one-line caption, threat. Reasoning models' `<think>` blocks are stripped; malformed replies count as
undecided.

| alert | policy |
|---|---|
| severity 3 (crawl, line) | sent at once marked `?`; a rejection sends a short retraction |
| severity 1 to 2 | held up to `timeout_s` (20 s): confirmed is sent `V`, rejected is never sent and stored as a false alarm, undecided or late is sent `?` |
| verifier queue full | sent `?` now: better unverified than late |

A verdict applies to every visit of that object (frame and zones), including ones closed in the meantime.

Models: NVIDIA **Cosmos-Reason2-8B** is the natural fit on a Jetson AGX Orin or Thor. It is a reasoning VLM for
physical-world video, recommended at 4 fps, which is the clip this sends, and NVIDIA's Video Search and
Summarization blueprint (2.4) uses it the same way, to review alerts raised by a CV pipeline. On an Orin NX 16 GB
next to the detector, a smaller quantized VLM fits; any OpenAI-compatible vision endpoint works, local or not.

Measured off the board (M1 laptop, `make e2e`): the frame grab, from the alert to four JPEGs out of the relay's
LL-HLS live edge, takes **1.15 s p50** over three runs. That is a one-second clip plus ffmpeg start-up. Model
time comes on top and depends on the model and the board. The box is the tracker's latest position while the
LL-HLS frames trail live by about 0.7 s, so a fast object can sit slightly off its box.

## 6. LoRa

LoRa is slow and rationed: a 40-byte message is on air for 82 ms at SF7 and 1.97 s at SF12 (125 kHz, 4/5,
explicit header, CRC; Semtech's formula with low-data-rate optimization where the symbol time exceeds 16 ms). In
the EU 868 MHz g1 sub-band a device may transmit 1 % of the time, 36 s per hour:

| SF | 40 B on air | per hour at 1 % |
|---|---|---|
| 7 | 82.2 ms | 438 |
| 8 | 154.1 ms | 233 |
| 9 | 287.7 ms | 125 |
| 10 | 534.5 ms | 67 |
| 11 | 1069.1 ms | 33 |
| 12 | 1974.3 ms | 18 |

So: alerts about one object within 1.5 s become one message; the same (camera, zone, class) does not alert again
within the cooldown unless more severe; the queue sends highest severity first, replaces a queued message about
the same object, and drops anything older than `max_age_s`. The duty cycle is a sliding window over actual
airtime. Answers to questions go out as one short line (numbers first: `88 VEHI sector-4 +31% vs 67 ns`).

Alert line, readable on a phone in the Meshtastic app:

```
!3a7|c2|fenceN|PER|crawl+wire+night+zone|2140|40s|V
 | |  |   |     |   |                     |    |   +-- V verified by the VLM, ? not (yet); retraction: !0a7|c2|X
 | |  |   |     |   |                     |    +------ duration
 | |  |   |     |   |                     +----------- local time
 | |  |   |     |   +--------------------------------- reasons, most severe first (crawl, line names, night, zone, loiter)
 | |  |   |     +------------------------------------- PER / VEH / ANI
 | |  |   +------------------------------------------- zone (aliases in [lora.alias])
 | |  +----------------------------------------------- camera
 | +-------------------------------------------------- sequence, 2 hex digits
 +---------------------------------------------------- severity 1-3
```

Binary mode (raw LoRa, not Meshtastic text) compresses with zlib and a preset dictionary of the strings alerts
are made of, so even the 51-byte line above shrinks to 35 bytes; without the dictionary zlib cannot shrink
messages this short. Messages longer than the MTU are fragmented (two-byte header, up to 15 fragments, reassembled with
a timeout). Transports: stdout, `udp://` to `wildguard lora-sim` (which decodes and keeps its own duty-cycle
account), and `meshtastic[:/dev/ttyUSB0]` through the optional `meshtastic` package.

## 7. Running

```bash
cd examples/wildguard
make demo                                         # synthetic 28 days, the example questions, no camera or model
python -m wildguard run site.toml --http 127.0.0.1:8090
python -m wildguard ask site.toml "how many vehicles crossed the gate this week vs last week?"
python -m wildguard reindex site.toml             # embed, offline, events with no vector or a changed text
```

`site.example.toml` is a four-camera site (gate road with a counting line, north fence with a wire line and a
restricted perimeter zone, waterhole, restricted sector 4) with every option commented. Camera names must match
the relay's stream names (`jrt-push --stream c2`), since keyframes and clip links are fetched by name. `forward`
passes each camera's object datagrams on to `jrt-push --objects`, so the browser overlay keeps working.

HTTP API (with `--http`): `/api/ask?q=...` (the answer, the radio line, the tool calls and their raw results),
`/api/events?period=...&limit=...`, `/api/status` (cameras, verifier queue and latency, embedder and crop
counters, radio budget).

## 8. Measured

| what | result |
|---|---|
| synthetic history through the real service | 28 days, 140,000 object frames to 6,050 events, 1.5 s on an M1 |
| questions, rule path | 0 to 3 ms each on 6,000 events |
| radio, synthetic month | 370 messages, 92 s of airtime in 28 days at SF9 (limit: 36 s per hour) |
| frame grab for verification | 1.15 s p50 (4 frames, jrt-relay LL-HLS live edge, with token) |
| crop grab for image vectors | 40 ms p50 (1 frame, same stream) |
| vector search, 1024-d, numpy | 9 ms on 6,200 events, 30 to 36 ms on 26,000 (whole search: SQL filters, BM25, scoring, fusion) |
| vector search, no numpy | 0.6 s on 26,000 events (it was 1.0 s on 20,000 before the in-memory index) |
| tests | 49 unit tests (rules, store, periods, tools, grounding, verdict parsing, the alert cascade, vector index with and without numpy, embedder retries and sweep, image search, airtime, duty cycle, codec, fragments) in about 12 s; 2 end-to-end tests with the real binaries |
| Python | 3.11 and 3.14 locally; CI: 3.10, 3.12, 3.13 and the end-to-end job |

The end-to-end tests run jrt-synth's noisy detections through jrt-track into the service (a person, a car and a
dog become person, vehicle and wildlife sightings, with restricted-zone and line alerts), then a second pipeline
adds x264, jrt-push and jrt-relay with a token: an alert makes the verifier pull four JPEGs from the live
playlist, a stand-in VLM endpoint confirms with a caption, the event is marked verified and found by searching
for words of the caption; each of the three objects' crops is cut from the same stream and sent to a stand-in
image-embedding endpoint as a JPEG data URL.

**Not yet measured**: anything on the board (detector on Metis into jrt-track into WildGuard on the same Orin NX),
a real VLM's latency and accuracy on real night footage, a real image-embedding model's retrieval quality (the
tests use a stand-in that embeds words), and LoRa over the air.

## 9. Limits

- Classes are what the detector outputs. A COCO detector sees a person, not a poacher, and not a weapon; those
  need a model trained for them, and its labels go in `[classes]`. Open-vocabulary detectors (NanoOWL on Orin,
  YOLOE) widen the label set without retraining; the VLM caption covers attributes either way.
- Crawl is a box-shape heuristic: a person sitting, bending or partly hidden can look wide. That is why crawl
  alerts go through the verifier, and why a rejection retracts them.
- Night is a clock window, not a light level.
- Sightings are not individuals (no re-ID); a track lost and found again is two sightings.
- The grounding check covers numbers, not names: a model could still put a true number on the wrong camera. The
  raw tool results are returned with every answer for that reason.
- The baseline needs history: nothing is called unusual in the first three days.
- Vector search is brute force: about 200 MB of float16 per 100,000 events at 1024 dimensions, and tens of
  milliseconds per question. Past a few hundred thousand events, use shorter vectors (`dimensions`), a shorter
  retention, or an ANN index (sqlite-vec, FAISS on the GPU).
- An object's crop is taken once, from the live edge, a second or two after the tracker saw it: a fast object
  can be partly outside the crop, and one that left the frame is not in it. A detector that sends its own crop
  with the detection would fix this.
