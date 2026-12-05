"""Synthetic site history, for trying WildGuard without weeks of footage.

Generates tracked-object streams (the same JSON jrt-track sends) for the
example site and replays them through the real service on a simulated
clock: event building, rules, alert routing and the store all run exactly
as live. Patterns are deliberately ordinary (wildlife at dawn and dusk,
workday traffic at the gate), plus a handful of incidents to ask about:

  - vehicles in sector-4 up about a third this week over last
  - a person crawling across the north fence wire last night
  - a white pickup in sector-4 at night two nights ago (captioned as a VLM would)
  - a burst of vehicles at the gate at 02:00 last night (unusual for that hour)
  - a detector false alarm at the waterhole, rejected by the verifier
"""
from __future__ import annotations

import math
import random
import time

from . import intent, lora
from .config import Site
from .service import Service
from .store import Store

H = 3600.0
DAY = 86400.0

# (camera, detector label, zone-ish y band, rate per hour by hour of day, weekday factor)
def _rate(cam: str, label: str, hour: int, weekday: int) -> float:
    dawn_dusk = math.exp(-((hour - 6.5) ** 2) / 2) + math.exp(-((hour - 18) ** 2) / 2)
    day = 1.0 if 7 <= hour < 18 else 0.0
    workday = 1.0 if weekday < 5 else 0.35
    if cam == "c3" and label in ("elephant", "zebra", "giraffe"):
        return 0.3 + 3.0 * dawn_dusk
    if cam == "c1" and label == "truck":
        return 0.04 + 1.8 * day * workday
    if cam == "c1" and label == "person":
        return 0.02 + 0.8 * day
    if cam == "c4" and label == "car":
        return 0.01 + 1.2 * day
    if cam == "c2" and label == "elephant":
        return 0.05 + 0.25 * dawn_dusk
    return 0.0


SIZE = {"person": (0.04, 0.16), "truck": (0.2, 0.13), "car": (0.17, 0.1), "elephant": (0.14, 0.15),
        "zebra": (0.08, 0.08), "giraffe": (0.06, 0.2)}


def _track(rng: random.Random, label: str, t0: float, dur: float, y: float, crawl: bool = False,
           cross_y: float | None = None) -> list[tuple[float, list[float]]]:
    """Positions once a second: a box moving left to right at ground line y (or down through cross_y)."""
    w, h = (0.14, 0.05) if crawl else SIZE.get(label, (0.08, 0.1))
    out = []
    n = max(3, int(dur))
    for i in range(n + 1):
        f = i / n
        x = 0.05 + 0.85 * f
        yy = y if cross_y is None else cross_y - 0.08 + 0.16 * f
        yy += rng.uniform(-0.005, 0.005)
        out.append((t0 + i, [x - w / 2, yy - h, x + w / 2, yy]))
    return out


def generate(site: Site, store: Store, days: int = 21, now: float | None = None, seed: int = 7,
             quiet: bool = True) -> dict:
    rng = random.Random(seed)
    now = time.time() if now is None else now
    start = now - days * DAY
    samples: list[tuple[float, str, int, str, list[float], float]] = []   # t, cam, track, label, box, score
    tid = {c.name: 0 for c in site.cameras}
    marks: dict[str, tuple[str, int]] = {}

    def add(cam, label, t0, dur, y, score=0.85, **kw):
        tid[cam] += 1
        for t, box in _track(rng, label, t0, dur, y, **kw):
            if t < now:
                samples.append((t, cam, tid[cam], label, box, score))
        return tid[cam]

    this_monday = _monday(now)
    t = _hour_floor(start)
    while t < now:
        lt = time.localtime(t)
        for cam, label in (("c3", "elephant"), ("c3", "zebra"), ("c3", "giraffe"), ("c1", "truck"),
                           ("c1", "person"), ("c4", "car"), ("c2", "elephant")):
            lam = _rate(cam, label, lt.tm_hour, lt.tm_wday)
            if cam == "c4" and t >= this_monday:
                lam *= 1.35
            for _ in range(_poisson(rng, lam)):
                y = {"c1": 0.8, "c2": 0.6, "c3": 0.7, "c4": 0.6}[cam]
                dur = rng.uniform(8, 40) if cam == "c1" else rng.uniform(15, 90)   # traffic passes through
                add(cam, label, t + rng.uniform(0, H - 120), dur, y)
        t += H

    night0 = intent.parse_period("last night", now, site.rules.night).t0   # 19:00 by default
    marks["crawl"] = ("c2", add("c2", "person", night0 + 2 * H + 40 * 60, 40, 0.85, crawl=True, cross_y=0.85))
    marks["pickup"] = ("c4", add("c4", "car", night0 - DAY + 3 * H + 10 * 60, 70, 0.6))
    burst = night0 + 7 * H   # 02:00
    for i in range(6):
        add("c1", "truck", burst + 5 + i * 300, 30, 0.8)
    fa = now - 5 * H
    marks["false"] = ("c3", add("c3", "person", fa, 6, 0.7, score=0.42))

    samples.sort(key=lambda s: s[0])
    radio = lora.Radio({**site.lora, "transport": "null"}, clock=lambda: clock[0])
    clock = [start]
    svc = Service(site, store, radio=radio, clock=lambda: clock[0])
    i, frames = 0, 0
    while i < len(samples):
        t = samples[i][0]
        clock[0] = t
        by_cam: dict[str, list] = {}
        while i < len(samples) and samples[i][0] == t:
            _, cam, track, label, box, score = samples[i]
            by_cam.setdefault(cam, []).append({"id": track, "label": label, "score": score, "box": box,
                                               "coast": False})
            i += 1
        for cam, objs in by_cam.items():
            svc.handle(cam, {"w": 1920, "h": 1080, "objects": objs}, t)
            frames += 1
        svc.step(t)
    clock[0] = now
    svc.step(now + 10)   # close what is still open

    # What a VLM verifier would have said about two of them.
    def mark(key, verified, caption):
        cam, track = marks[key]
        store.query("UPDATE events SET verified=?, caption=?, text=text || ', ' || ? WHERE cam=? AND track=?",
                    (verified, caption, caption, cam, track))
    mark("pickup", 1, "white pickup truck driving without lights")
    mark("crawl", 1, "person crawling under the fence wire, dark clothing, carrying a long object")
    mark("false", 0, "no person, a tree stump")
    n = store.query("SELECT COUNT(*) AS n FROM events")[0]["n"]
    out = {"days": days, "frames": frames, "events": n, "alerts": svc.stats["alerts"],
           "radio_sent": radio.stats["sent"], "radio_airtime_s": round(radio.stats["airtime_s"], 2)}
    svc.stop()
    return out


def _poisson(rng: random.Random, lam: float) -> int:
    if lam <= 0:
        return 0
    k, p, L = 0, 1.0, math.exp(-lam)
    while True:
        p *= rng.random()
        if p <= L:
            return k
        k += 1


def _hour_floor(ts: float) -> float:
    lt = time.localtime(ts)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, lt.tm_hour, 0, 0, 0, 0, -1))


def _midnight(ts: float) -> float:
    lt = time.localtime(ts)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, 0, 0, 0, 0, 0, -1))


def _monday(ts: float) -> float:
    m = _midnight(ts)
    lt = time.localtime(m)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday - lt.tm_wday, 0, 0, 0, 0, 0, -1))
