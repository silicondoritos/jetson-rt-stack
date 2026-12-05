"""What is unusual: counts far above this camera's normal for the hour, and first sightings.

Baseline: sightings per (camera, class) per hour, from this site's own
history. With three weeks or more the baseline is per hour-of-week (Tuesday
21:00 against previous Tuesdays at 21:00, so weekly patterns like workday
traffic are normal); with three days or more, per hour-of-day; with less,
nothing is called unusual. An hour is unusual when its count is at least
min_count and the Poisson probability of seeing that many, given the
baseline rate, is below alpha. No model: a ranger can check the arithmetic.
"""
from __future__ import annotations

import math
import time

from . import tools
from .events import FRAME

DAY = 86400.0


def poisson_sf(k: int, lam: float) -> float:
    """P(X >= k) for X ~ Poisson(lam), summed in log space so tiny tails stay accurate."""
    if k <= 0:
        return 1.0
    if lam <= 0:
        return 0.0
    total = 0.0
    for i in range(k, k + 400):
        term = math.exp(-lam + i * math.log(lam) - math.lgamma(i + 1))
        total += term
        if i > lam and term < total * 1e-15:
            break
    return min(1.0, total)


def _hour_start(ts: float) -> float:
    lt = time.localtime(ts)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, lt.tm_hour, 0, 0, 0, 0, -1))


def anomalies(ctx: tools.Ctx, alpha: float = 1e-3, min_count: int = 3, **args) -> dict:
    q = tools.build_query(ctx, args)
    q.zones, q.any_zone = [], False   # rates are per camera, whole frame
    w, p = q.where()
    first = ctx.store.query("SELECT MIN(t_start) AS t FROM events WHERE zone = ?", (FRAME,))[0]["t"]
    coverage = 0.0 if first is None else max(0.0, q.t0 - first)
    out = {"tool": "anomalies", "query": q.describe(), "anomalies": []}
    if coverage < 3 * DAY:
        out["note"] = (f"Not enough history to say what is unusual: {coverage / DAY:.1f} days before {q.period}, "
                       f"3 needed.")
        return out
    weekly = coverage >= 21 * DAY
    units = min(8, int(coverage // (7 * DAY))) if weekly else min(28, int(coverage // DAY))
    step = 7 * DAY if weekly else DAY
    out["baseline"] = f"{units} {'weeks, same hour of week' if weekly else 'days, same hour of day'}"

    rows = ctx.store.query(f"SELECT cam, label, t_start FROM events WHERE {w}", p)
    observed: dict[tuple[str, str, float], int] = {}
    for r in rows:
        k = (r["cam"], r["label"], _hour_start(r["t_start"]))
        observed[k] = observed.get(k, 0) + 1

    found = []
    for (cam, label, h0), k in observed.items():
        if k < min_count:
            continue
        hist = 0
        for u in range(1, units + 1):
            a = h0 - u * step
            hist += ctx.store.query(
                "SELECT COUNT(*) AS n FROM events WHERE zone = ? AND cam = ? AND label = ? AND t_start >= ? AND "
                "t_start < ? AND (verified IS NULL OR verified = 1)", (FRAME, cam, label, a, a + 3600))[0]["n"]
        lam = (hist + 0.5) / units   # add-half: an hour never seen before still has a small nonzero rate
        pv = poisson_sf(k, lam)
        if pv < alpha:
            found.append({"kind": "rate", "cam": cam, "label": label, "t": h0,
                          "hour": time.localtime(h0).tm_hour, "count": k, "expected": round(lam, 2), "p": pv})
    found.sort(key=lambda a: a["p"])

    seen_before = {(r["cam"], r["label"]) for r in ctx.store.query(
        "SELECT DISTINCT cam, label FROM events WHERE zone = ? AND t_start < ?", (FRAME, q.t0))}
    firsts: dict[tuple[str, str], float] = {}
    for r in rows:
        key = (r["cam"], r["label"])
        if key not in seen_before:
            firsts[key] = min(firsts.get(key, r["t_start"]), r["t_start"])
    found += [{"kind": "new", "cam": c, "label": lb, "t": t} for (c, lb), t in sorted(firsts.items(),
                                                                                       key=lambda x: x[1])]
    out["anomalies"] = found
    return out
