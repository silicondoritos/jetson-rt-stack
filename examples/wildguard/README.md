# WildGuard   off-grid camera monitoring you can ask questions, over LoRa

Cameras watch a fence line, a gate, a waterhole. WildGuard turns what the tracker sees into **events** (who,
where, when, for how long, which rule), answers questions about them with numbers it **computed**, not
generated, has a vision-language model **double-check alerts** before they cost radio airtime, and sends
alerts and answers over **LoRa** within the legal duty cycle.

```
camera -> NVENC -> jrt-push -> jrt-relay -> browsers, LL-HLS, recordings          (examples/jrt_toolkit)
   \-> detector (Metis / TensorRT) -> jrt-track -> objects (UDP JSON)
                                                    |
                                     wildguard run  v
         visits + zones + lines + rules -> SQLite (FTS5 + vectors) <- ask / HTTP API <- LLM (optional, tool calls)
                       | alert                     ^ caption   ^ text vectors, image vectors of each object's crop
                       v                           |
               merge, cooldown -> VLM verifier: 4 frames from the relay's live edge (Cosmos-Reason2, any VLM)
                       |
                       v
               LoRa: priority queue, Semtech airtime, 1 % duty cycle -> Meshtastic / raw LoRa / UDP sim
```

```
$ make demo
28 days of synthetic history for example-reserve: 139,892 object frames -> 6,050 events, 528 alerts,
370 radio messages (91.62 s airtime) in 1.5 s

Q: How many vehicles in sector 4 this week compared to last week?
   -> compare({"zones": ["sector-4"], "labels": ["vehicle"]}) [rules, 2 ms]
   88 vehicles in sector-4 this week, up 31% from 67 in the same days last week (p=0.11: within normal variation).
   radio (30 B, 226 ms at SF9): 88 VEHI sector-4 +31% vs 67 ns

Q: Anyone crawling near the fence last night?
   -> list_events({"zones": ["fence-north"], "labels": ["person"], "flags": ["crawl", "night"]}) [rules, 0 ms]
   1 person crawling at night in fence-north last night:
   - Thu 21:40 person in fence-north on c2, 40 s [crawl, restricted] (verified: person crawling under the
     fence wire, dark clothing, carrying a long object)

Q: Find a white pickup
   - Wed 22:10 car in view on c4, 70 s [night] (verified: white pickup truck driving without lights)

Q: Anything unusual last night?
   - 6 vehicles on c1 at 02:00, usually 0.2 (p=3e-08)
   - first person ever seen on c2 (Thu 21:40)
```

What makes it trustworthy rather than just impressive:

- **Every number comes from SQL.** Questions become calls to seven query tools (count, compare, busiest hours,
  list, search, anomalies, status). An LLM, if configured, only chooses the tools and words the answer; any
  number in its prose that is not in the tool results gets the answer replaced by the template.
- **Changes come with a p-value.** "+31 %" on 67 sightings is within normal variation (p = 0.11); the radio line
  says `ns`. Unusual hours are judged against this camera's own baseline for that hour of the week (Poisson).
- **Sightings, not individuals.** An animal that leaves and returns is two sightings; the docs say so and so does
  the LLM prompt. Re-identification is a separate problem.
- **The VLM only runs when a rule fires.** Detector + tracker are always on; the GPU wakes for alerts. Its
  verdict gates the radio (false alarms cost no airtime) and its caption makes events searchable by things the
  detector cannot output ("white pickup", "carrying a long object").
- **Search sees what the detector cannot name.** Words (BM25 with a concept table), text vectors and image
  vectors of each object's crop (NV-CLIP style), fused by rank. "White pickup" finds an uncaptioned truck.
  Vectors are never silently lost: failed batches are retried, and an idle sweep embeds anything missing or
  re-captioned. With numpy, a question over 26,000 events takes about 30 ms.
- **Airtime is computed, not hoped for.** Semtech's formula, a sliding 1 % window, merged alerts, cooldowns,
  severity first, stale messages dropped.

## Run

```bash
make demo                                    # no camera, no model: synthetic history, the example questions
make test                                    # 49 unit tests, about 12 s
make e2e                                     # real jrt-synth -> jrt-track -> wildguard, + relay and live verification

python -m wildguard run site.toml --http 127.0.0.1:8090     # the service; camera names = relay stream names
python -m wildguard ask site.toml "anyone at the fence after 22:00?"
curl 'http://127.0.0.1:8090/api/ask?q=how+many+vehicles+today'
python -m wildguard airtime --bytes 40       # SF7: 82 ms, 438 per hour at 1 %; SF12: 1974 ms, 18 per hour
```

Per camera, point its tracker at the port in the site file (`jrt-track --out udp://127.0.0.1:5711`), and set
`forward` there if the browser overlay should keep getting the same objects. Models are optional sections in
the site file; any OpenAI-compatible endpoint works (an NVIDIA NIM, vLLM, llama.cpp server, Ollama). The core is
the Python standard library only (3.10+; TOML configs on 3.10 need `pip install tomli`).

## Files

| | |
|---|---|
| `wildguard/events.py` | tracked objects to visits; zones, lines, crawl/loiter/night rules, alerts |
| `wildguard/store.py` | SQLite (WAL) events, FTS5 index, vectors + in-memory index (numpy optional), crash recovery |
| `wildguard/tools.py`, `intent.py`, `answer.py` | the query tools, questions to tool calls, templated answers |
| `wildguard/llm.py` | OpenAI-compatible client, tool-calling loop, numeric grounding check |
| `wildguard/anomaly.py`, `semantic.py` | Poisson baselines; BM25 + concept expansion + text and image vectors (RRF) |
| `wildguard/verify.py` | live frames and object crops from jrt-relay, VLM verdict, bounded worker |
| `wildguard/lora.py` | airtime, duty cycle, alert codec, zlib dictionary, fragments, Meshtastic/UDP/stdout |
| `wildguard/service.py` | the run loop, the alert cascade, the embedding and crop workers |
| `wildguard/synth.py` | synthetic history through the real service, for the demo and tests |

Design, measurements and limits: **[docs/WILDGUARD.md](../../docs/WILDGUARD.md)**.
