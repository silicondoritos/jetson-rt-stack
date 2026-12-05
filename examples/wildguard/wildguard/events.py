"""Tracked objects to events.

An event is a *visit*: one tracked object (camera, track id) inside one zone,
from when it was first seen there until it has been gone for close_after_s.
Every camera has an implicit zone "frame" covering the whole image, so
"anything on camera 2" works without drawing zones. Visits carry what
happened during them as flags (crawl, loiter, night, crossed:<line>) and fire
alerts once per reason, the moment the reason first holds.

Input is jrt-track's object JSON (boxes normalized to [0,1]); time is the
receiver's wall clock, passed in so tests are deterministic.
"""
from __future__ import annotations

import time
from collections import deque
from dataclasses import dataclass, field

from . import geometry
from .config import COCO80, Camera, Rules, Site, Zone

FRAME = "frame"
SEVERITY = {"crawl": 3, "line": 3, "restricted": 2, "night": 2, "loiter": 1}


def _minutes(hhmm: str) -> int:
    h, m = hhmm.split(":")
    return int(h) * 60 + int(m)


def is_night(ts: float, window: tuple[str, str]) -> bool:
    lt = time.localtime(ts)
    m = lt.tm_hour * 60 + lt.tm_min
    a, b = _minutes(window[0]), _minutes(window[1])
    return (m >= a or m < b) if a > b else (a <= m < b)


@dataclass
class Visit:
    cam: str
    track: int
    label: str          # site class: person, vehicle, wildlife, or the tracker's own label
    raw_label: str      # the tracker's label (car, truck, dog...)
    zone: str
    t_start: float
    t_last: float
    max_score: float = 0.0
    n: int = 0              # detections (not coasted predictions)
    crawl_n: int = 0
    max_dist_m: float | None = None
    min_dist_m: float | None = None
    flags: set[str] = field(default_factory=set)
    reasons: set[str] = field(default_factory=set)   # alerts already fired
    tags: list[str] = field(default_factory=list)    # from the zone or crossed lines
    db_id: int | None = None
    promoted: bool = False
    closed: bool = False
    verified: int | None = None   # VLM verdict: 1 confirmed, 0 rejected, None not checked
    caption: str = ""
    box: list[float] = field(default_factory=list)   # last box, normalized, for keyframe overlays
    trail: deque = field(default_factory=lambda: deque(maxlen=60), repr=False)  # (t, box) at <= 10 Hz

    def span(self, seconds: float) -> list[float]:
        """The box covering everywhere the object was in the last `seconds`. A frame pulled from the
        stream lags the tracker by up to a segment or two, so a crop of the latest box alone can miss a
        moving object; the union cannot."""
        boxes = [b for t, b in self.trail if t >= self.t_last - seconds] or [self.box]
        return [min(b[0] for b in boxes), min(b[1] for b in boxes), max(b[2] for b in boxes),
                max(b[3] for b in boxes)]

    @property
    def duration(self) -> float:
        return max(0.0, self.t_last - self.t_start)

    @property
    def severity(self) -> int:
        return max((SEVERITY.get(r.split(":")[0], 1) for r in self.reasons), default=0)

    def text(self) -> str:
        """Searchable description: what a person would say about this event."""
        what = self.label + (" crawling" if "crawl" in self.flags else "")
        where = f"in {self.zone}" if self.zone != FRAME else "in view"
        parts = [f"{what} {where} on {self.cam}", f"for {self.duration:.0f} seconds",
                 "at night" if "night" in self.flags else "in daylight"]
        if self.raw_label != self.label:
            parts.append(self.raw_label)
        parts += sorted(f.replace(":", " ") for f in self.flags if f not in ("night", "crawl"))
        parts += sorted(r.replace(":", " ") for r in self.reasons)
        parts += self.tags
        if self.caption:
            parts.append(self.caption)
        return ", ".join(parts)


@dataclass
class Alert:
    visit: Visit
    reason: str     # restricted | crawl | loiter | night | line:<name>
    t: float


@dataclass
class Changes:
    promoted: list[Visit] = field(default_factory=list)  # visits that just passed min_visit_s
    alerts: list[Alert] = field(default_factory=list)
    closed: list[Visit] = field(default_factory=list)


class EventBuilder:
    def __init__(self, site: Site):
        self.site = site
        self.rules: Rules = site.rules
        self.visits: dict[tuple[str, int, str], Visit] = {}
        self.last_anchor: dict[tuple[str, int], tuple[tuple[float, float], float]] = {}

    def open_visits(self) -> list[Visit]:
        return [v for v in self.visits.values() if v.promoted]

    def _zones(self, cam: Camera) -> list[Zone | None]:
        return [None, *cam.zones]  # None = the implicit whole-frame zone

    def feed(self, cam_name: str, msg: dict, now: float) -> Changes:
        ch = Changes()
        cam = self.site.camera(cam_name)
        if cam is None:
            return ch
        w = float(msg.get("w") or 1)
        h = float(msg.get("h") or 1)
        night = is_night(now, self.rules.night)
        for o in msg.get("objects", []):
            box = o.get("box")
            if not isinstance(box, list) or len(box) != 4:
                continue
            tid = int(o.get("id", -1))
            raw = str(o.get("label", o.get("cls", "?")))
            if raw.isdigit() and int(raw) < len(COCO80):
                raw = COCO80[int(raw)]
            label = self.site.classes.get(raw, raw)
            coast = bool(o.get("coast", False))
            score = float(o.get("score", 0.0))
            p = geometry.anchor(box)
            bw, bh = (box[2] - box[0]) * w, (box[3] - box[1]) * h
            crawling = label == "person" and bh > 0 and bw / bh > self.rules.crawl_aspect
            dist = o.get("dist_m")

            crossed: list[str] = []
            prev = self.last_anchor.get((cam.name, tid))
            if prev is not None and now - prev[1] < self.rules.close_after_s:
                for ln in cam.lines:
                    if geometry.crossing(prev[0], p, ln.a, ln.b):
                        crossed.append(ln.name)
            self.last_anchor[(cam.name, tid)] = (p, now)

            for z in self._zones(cam):
                if z is not None and not geometry.inside(p, z.polygon):
                    continue
                zname = z.name if z else FRAME
                key = (cam.name, tid, zname)
                v = self.visits.get(key)
                if v is not None and v.label != label and v.promoted:  # the tracker changed its mind: new visit
                    v.closed = True
                    ch.closed.append(v)
                if v is None or v.label != label:
                    v = Visit(cam.name, tid, label, raw, zname, now, now, tags=list(z.tags) if z else [])
                    if z is not None and z.perimeter:
                        v.tags.append("perimeter")
                    self.visits[key] = v
                v.t_last = now
                v.box = list(box)
                if not v.trail or now - v.trail[-1][0] >= 0.1:
                    v.trail.append((now, v.box))
                if night:
                    v.flags.add("night")
                if not coast:
                    v.n += 1
                    v.max_score = max(v.max_score, score)
                    v.crawl_n += crawling
                    if isinstance(dist, (int, float)) and dist >= 0:
                        v.max_dist_m = dist if v.max_dist_m is None else max(v.max_dist_m, dist)
                        v.min_dist_m = dist if v.min_dist_m is None else min(v.min_dist_m, dist)
                for name in crossed:  # on every visit the object is in: "vehicles that crossed the gate in zone X"
                    v.flags.add(f"crossed:{name}")
                    ln = next(x for x in cam.lines if x.name == name)
                    v.tags += [t for t in ln.tags if t not in v.tags]
                self._evaluate(v, z, cam, now, ch)
        return ch

    def _evaluate(self, v: Visit, z: Zone | None, cam: Camera, now: float, ch: Changes) -> None:
        r = self.rules
        if not v.promoted:
            if v.duration < r.min_visit_s or v.n < 3:
                return
            v.promoted = True
            ch.promoted.append(v)
        if v.n >= 10 and v.crawl_n >= r.crawl_min_frac * v.n:
            v.flags.add("crawl")
        if v.label not in r.alert_classes:
            return

        def fire(reason: str) -> None:
            if reason not in v.reasons:
                v.reasons.add(reason)
                ch.alerts.append(Alert(v, reason, now))

        if z is not None and z.restricted:
            fire("restricted")
        if "crawl" in v.flags and z is None:
            fire("crawl")
        if v.duration >= r.loiter_s and (z is not None or not cam.zones):
            fire("loiter")
        if z is None and "night" in v.flags and cam.night_alert:
            fire("night")
        for f in list(v.flags) if z is None else []:  # the line alert is about the object, once
            if f.startswith("crossed:"):
                name = f.split(":", 1)[1]
                if any(ln.name == name and ln.alert for ln in cam.lines):
                    fire("line:" + name)

    def tick(self, now: float) -> Changes:
        """Close visits whose object has been gone for close_after_s. Call about once a second."""
        ch = Changes()
        for key, v in list(self.visits.items()):
            if now - v.t_last >= self.rules.close_after_s:
                del self.visits[key]
                if v.promoted:
                    v.closed = True
                    ch.closed.append(v)
        for key, (_, t) in list(self.last_anchor.items()):
            if now - t >= self.rules.close_after_s:
                del self.last_anchor[key]
        return ch
