"""The running service: object datagrams in; events, verdicts and radio messages out.

One thread owns the event builder and decides what to send (single writer, no
locks on event state). Three workers sit beside it, each behind a bounded
queue: the VLM verifier, the text embedder and the image embedder. Verdicts
come back over a queue the main loop drains, so a slow model never stalls
ingest.

Embeddings are never lost: a failed batch is retried with backoff (a request
the server refuses outright is split to find the one bad event), and when the
queue is idle the worker sweeps the store for closed events with no vector or
whose text changed since (a caption arrived while the queue was full).
Image embeddings are of each object's crop, grabbed from the relay's live edge
when the object is first established; a crop that is not taken then cannot be
taken later, so those are best effort and counted.

Alert policy (the cascade):
  - severity 3 (crawl, line crossing): sent at once marked '?', verified in the
    background; a rejection sends a short retraction.
  - severity 1-2: held for the verdict up to verify_timeout_s. Confirmed: sent
    'V'. Rejected: never sent, stored as a false alarm. No verdict in time
    (model busy, down, or undecided): sent '?'.
  - no verifier configured: everything is sent '?' after the merge window.
"""
from __future__ import annotations

import json
import queue
import selectors
import socket
import sqlite3
import threading
import time
from dataclasses import dataclass

from . import llm, lora, tools, verify
from .config import Site
from .events import FRAME, EventBuilder, Visit
from .store import Store


@dataclass
class Held:
    key: tuple[str, int]
    visit: Visit
    reasons: list[str]
    t: float
    sent: bool = False


class Service:
    def __init__(self, site: Site, store: Store, radio: lora.Radio | None = None, clock=time.time,
                 vlm: llm.Client | None = None, embedder: llm.Client | None = None, grab=None,
                 clip: llm.Client | None = None, crop=None):
        self.site, self.store, self.clock = site, store, clock
        self.builder = EventBuilder(site)
        self.radio = radio or lora.Radio(site.lora, clock)
        self.gate = lora.AlertGate(self.radio, site.rules.alert_cooldown_s)
        vcfg = site.models.get("vlm", {})
        self.verify_timeout = float(vcfg.get("timeout_s", 20))
        self.results: queue.Queue = queue.Queue()
        self.held: dict[tuple[str, int], Held] = {}
        self.recent: dict[tuple[str, int], list[Visit]] = {}   # closed visits, kept a while for late verdicts
        self.stats = {"datagrams": 0, "bad": 0, "alerts": 0, "false_alarms": 0, "events": 0}
        self.verify_ms: list[tuple[float, float]] = []   # (grab, judge) per verdict, last 100
        self.verifier = None
        if vlm is not None:
            frames, fps = int(vcfg.get("frames", 4)), float(vcfg.get("fps", 4))
            grab = grab or (lambda j: verify.grab_frames(site.relay, j.visit.cam, j.visit.box, frames, fps,
                                                         site.relay_token))
            self.verifier = verify.Verifier(vlm, grab, lambda j, v: self.results.put(("verdict", j, v)),
                                            int(vcfg.get("queue", 8)), fps)
        self.halt = threading.Event()
        self.embedder = embedder
        self.embed_q: queue.Queue = queue.Queue(maxsize=256)
        self.embed_skip: set[int] = set()     # events the server refused to embed (kept out of the sweep)
        self.embed_stats = {"done": 0, "errors": 0, "refused": 0, "queue_full": 0, "last_error": ""}
        self.workers: list[threading.Thread] = []
        if embedder is not None:
            self.backfill_idle_s = float(embedder.cfg.get("backfill_idle_s", 10))
            self.retry_s = float(embedder.cfg.get("retry_s", 2))   # first backoff; doubles up to 60 s
            self._spawn(self._embed_worker, "embedder")
        self.clip = clip
        ccfg = clip.cfg if clip is not None else {}
        self.clip_q: queue.Queue = queue.Queue(maxsize=int(ccfg.get("queue", 16)))
        self.clip_stats = {"done": 0, "dropped": 0, "no_frame": 0, "errors": 0, "last_error": ""}
        self.clip_ms: list[tuple[float, float]] = []   # (grab, embed) per crop, last 100
        margin, side = float(ccfg.get("margin", 0.15)), int(ccfg.get("side", 448))
        self.crop_lag_s = float(ccfg.get("lag_s", 3.0))   # how far the stream's live edge can trail the tracker
        self.crop = crop or (lambda cam, box: verify.grab_crop(site.relay, cam, box, margin, side, site.relay_token))
        if clip is not None:
            self._spawn(self._clip_worker, "clip")
        self.ctx = tools.Ctx(site, store, clock, embedder, self.live, clip)

    def _spawn(self, fn, name: str) -> None:
        th = threading.Thread(target=fn, name=name, daemon=True)
        th.start()
        self.workers.append(th)

    # --- ingest ---------------------------------------------------------------------------------------------

    def handle(self, cam: str, data: bytes | dict, now: float | None = None) -> None:
        now = self.clock() if now is None else now
        if isinstance(data, (bytes, bytearray)):
            try:
                msg = json.loads(data)
            except (ValueError, UnicodeDecodeError):
                self.stats["bad"] += 1
                return
        else:
            msg = data
        self.stats["datagrams"] += 1
        ch = self.builder.feed(cam, msg, now)
        for v in ch.promoted:
            self.store.save(v)
            self.stats["events"] += 1
            if v.zone == FRAME:
                self._clip(v)
        for v in ch.closed:
            self.store.save(v)
            self._embed(v)
        for a in ch.alerts:
            self.store.save(a.visit)
            self.gate.add(a)
            self.stats["alerts"] += 1

    def step(self, now: float | None = None) -> None:
        """Housekeeping: close visits, route merged alerts, apply verdicts, send. Call a few times a second."""
        now = self.clock() if now is None else now
        for v in self.builder.tick(now).closed:
            self.store.save(v)
            self._embed(v)
            self.recent.setdefault((v.cam, v.track), []).append(v)
        for k in [k for k, vs in self.recent.items() if now - vs[-1].t_last > 2 * self.verify_timeout + 60]:
            del self.recent[k]
        for k, v, reasons in self.gate.ready(now):
            self._route(k, v, reasons, now)
        while True:
            try:
                kind, job, verdict = self.results.get_nowait()
            except queue.Empty:
                break
            if kind == "verdict":
                self._verdict(job, verdict, now)
        for k, h in list(self.held.items()):
            if not h.sent and now - h.t >= self.verify_timeout:
                self.gate.send(k, h.visit, h.reasons, "?", now)
                h.sent = True
        self.radio.pump()

    def _route(self, k, v: Visit, reasons: list[str], now: float) -> None:
        sev = lora.severity(reasons)
        if self.verifier is None:
            self.gate.send(k, v, reasons, "?", now)
            return
        prev = self.held.get(k)
        if prev is not None and not prev.sent:  # still waiting on this object's verdict: one message, all reasons
            prev.reasons = sorted(set(prev.reasons) | set(reasons))
            return
        h = Held(k, v, reasons, now)
        if sev >= 3:
            self.gate.send(k, v, reasons, "?", now)
            h.sent = True
        if self.verifier.submit(verify.Job(v, reasons, now)):
            self.held[k] = h
        elif not h.sent:  # verifier saturated: better unverified than late
            self.gate.send(k, v, reasons, "?", now)

    def _siblings(self, v: Visit) -> list[Visit]:
        """Every open visit of the same object (frame and zones): a verdict is about the object."""
        sib = [x for x in self.builder.visits.values() if x.cam == v.cam and x.track == v.track and x.promoted]
        sib += [x for x in self.recent.get((v.cam, v.track), []) if x.t_last >= v.t_start - 60 and x not in sib]
        return sib if v in sib else [v, *sib]

    def _verdict(self, job: verify.Job, vd: verify.Verdict, now: float) -> None:
        self.verify_ms = (self.verify_ms + [(vd.grab_ms, vd.judge_ms)])[-100:]
        k = (job.visit.cam, job.visit.track)
        h = self.held.pop(k, None)
        if vd.confirmed is not None:
            for x in self._siblings(job.visit):
                x.verified = 1 if vd.confirmed else 0
                if vd.caption:
                    x.caption = vd.caption
                self.store.save(x)
                self._embed(x)
        if h is None:
            return
        if vd.confirmed is True:
            if not h.sent:
                self.gate.send(k, h.visit, h.reasons, "V", now)
        elif vd.confirmed is False:
            self.stats["false_alarms"] += 1
            if h.sent:
                self.gate.retract(k, h.visit)
        elif not h.sent:
            self.gate.send(k, h.visit, h.reasons, "?", now)

    # --- text embeddings ------------------------------------------------------------------------------------

    def _embed(self, v: Visit) -> None:
        if self.embedder is None or v.db_id is None:
            return
        try:
            self.embed_q.put_nowait((v.db_id, v.text()))
        except queue.Full:
            self.embed_stats["queue_full"] += 1   # the idle sweep finds it later

    def _embed_batch(self, batch: list[tuple[int, str]]) -> bool:
        """True when the batch is settled (stored, or refused for good); False to retry it later."""
        try:
            vecs = self.embedder.embed([t for _, t in batch])
            if len(vecs) != len(batch):
                raise llm.Error(f"{len(vecs)} vectors for {len(batch)} texts", status=400)
        except llm.Error as e:
            self.embed_stats["errors"] += 1
            self.embed_stats["last_error"] = str(e)[:200]
            if not e.permanent:
                return False
            if len(batch) == 1:
                self.embed_skip.add(batch[0][0])
                self.embed_stats["refused"] += 1
                return True
            return all([self._embed_batch([x]) for x in batch])   # find the one the server refuses
        for (eid, text), vec in zip(batch, vecs, strict=True):
            self.store.set_embedding(eid, self.embedder.model, vec, text)
        self.embed_stats["done"] += len(batch)
        return True

    def _embed_worker(self) -> None:
        batch: list[tuple[int, str]] = []
        backoff, idle, sweeping = 0.0, 0.0, False
        while not self.halt.is_set():
            try:
                if not batch:
                    try:
                        batch = [self.embed_q.get(timeout=0 if sweeping else 1.0)]
                        idle = 0.0
                    except queue.Empty:
                        idle += 0 if sweeping else 1.0
                        if not sweeping and idle < self.backfill_idle_s:
                            continue
                        idle = 0.0   # idle: sweep for events that never got a vector, or got a new caption
                        batch = [(r["id"], r["text"]) for r in
                                 self.store.stale_embeddings(self.embedder.model, 32, self.embed_skip)]
                        sweeping = bool(batch)   # keep sweeping back to back until nothing is stale
                        if not batch:
                            continue
                    while len(batch) < 32:
                        try:
                            batch.append(self.embed_q.get_nowait())
                        except queue.Empty:
                            break
                if self._embed_batch(batch):
                    batch, backoff = [], 0.0
                else:
                    backoff = min(60.0, backoff * 2 or self.retry_s)
                    self.halt.wait(backoff)
            except sqlite3.ProgrammingError:   # store closed under us: shutting down
                return

    # --- image embeddings -----------------------------------------------------------------------------------

    def _clip(self, v: Visit) -> None:
        if self.clip is None or v.db_id is None or len(v.box) != 4:
            return
        try:
            self.clip_q.put_nowait((v.db_id, v.cam, v.span(self.crop_lag_s)))
        except queue.Full:
            self.clip_stats["dropped"] += 1

    def _clip_worker(self) -> None:
        while not self.halt.is_set():
            try:
                eid, cam, box = self.clip_q.get(timeout=1.0)
            except queue.Empty:
                continue
            t0 = time.perf_counter()
            try:
                jpeg = self.crop(cam, box)
            except Exception as e:  # noqa: BLE001 - a bad grab must not kill the worker
                jpeg = None
                self.clip_stats["last_error"] = f"crop: {e}"[:200]
            if not jpeg:
                self.clip_stats["no_frame"] += 1
                continue
            t1 = time.perf_counter()
            vec = None
            for attempt in range(3):   # the crop cannot be taken again later: retry transient failures here
                try:
                    vec = self.clip.embed([verify.data_url(jpeg)], input_type="")[0]
                    break
                except llm.Error as e:
                    self.clip_stats["errors"] += 1
                    self.clip_stats["last_error"] = str(e)[:200]
                    if e.permanent or self.halt.wait(2.0 * (attempt + 1)):
                        break
            if vec is None:
                continue
            try:
                self.store.set_embedding(eid, self.clip.model, vec)
            except sqlite3.ProgrammingError:
                return
            self.clip_stats["done"] += 1
            self.clip_ms = (self.clip_ms + [((t1 - t0) * 1000, (time.perf_counter() - t1) * 1000)])[-100:]

    # --- state ----------------------------------------------------------------------------------------------

    def live(self) -> dict:
        return {"open_visits": len([v for v in self.builder.visits.values() if v.promoted and v.zone == "frame"]),
                "verify_queue": self.verifier.pending() if self.verifier else 0,
                "verified": self.verifier.confirmed if self.verifier else 0,
                "rejected": self.verifier.rejected if self.verifier else 0,
                "verify_grab_ms_p50": _p50([g for g, _ in self.verify_ms]),
                "verify_judge_ms_p50": _p50([j for _, j in self.verify_ms]),
                "lora_budget_pct": self.radio.duty.left_pct(self.clock()),
                "radio": self.radio.budget(),
                **({"embed": {**self.embed_stats, "queue": self.embed_q.qsize()}} if self.embedder else {}),
                **({"clip": {**self.clip_stats, "queue": self.clip_q.qsize(),
                             "grab_ms_p50": _p50([g for g, _ in self.clip_ms]),
                             "embed_ms_p50": _p50([e for _, e in self.clip_ms])}} if self.clip else {}),
                **self.stats}

    def stop(self) -> None:
        self.halt.set()
        if self.verifier:
            self.verifier.stop()
        for th in self.workers:
            th.join(timeout=5)


def _p50(xs: list[float]) -> float | None:
    return round(sorted(xs)[len(xs) // 2], 1) if xs else None


def _udp_addr(spec: str) -> tuple[str, int]:
    s = spec[6:] if spec.startswith("udp://") else spec
    host, _, port = s.rpartition(":")
    return host or "0.0.0.0", int(port)


def run(svc: Service, stop: threading.Event, tick_s: float = 0.2) -> None:
    """Receive every camera's object datagrams until `stop` is set."""
    sel = selectors.DefaultSelector()
    fwd = {}
    out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for cam in svc.site.cameras:
        if not cam.objects:
            continue
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(_udp_addr(cam.objects))
        s.setblocking(False)
        sel.register(s, selectors.EVENT_READ, cam.name)
        if cam.forward:
            fwd[cam.name] = _udp_addr(cam.forward)
    next_step = 0.0
    try:
        while not stop.is_set():
            for key, _ in sel.select(timeout=tick_s):
                for _ in range(256):
                    try:
                        data = key.fileobj.recv(65536)
                    except BlockingIOError:
                        break
                    if key.data in fwd:
                        out.sendto(data, fwd[key.data])
                    svc.handle(key.data, data)
            now = svc.clock()
            if now >= next_step:
                svc.step(now)
                next_step = now + tick_s
    finally:
        for key in list(sel.get_map().values()):
            key.fileobj.close()
        sel.close()
        out.close()
        svc.stop()
