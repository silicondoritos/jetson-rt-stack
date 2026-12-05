"""Query tools: the only way an answer gets its facts.

Each tool is a parameterized SQL query over the event store. The rule-based
parser and an LLM call the same tools with the same arguments; every number
in an answer comes out of one of these functions, never out of a model.

What is counted: *sightings*, i.e. visits (one tracked object in one zone,
see events.py). An animal that leaves and comes back is two sightings; the
tracker does not re-identify individuals. Visits the VLM rejected as false
alarms are excluded unless include_rejected is set.
"""
from __future__ import annotations

import time
from dataclasses import dataclass, field
from typing import Callable

from . import intent
from .config import Site
from .events import FRAME
from .store import Store, row_dict


@dataclass
class Ctx:
    site: Site
    store: Store
    now: Callable[[], float] = time.time
    embedder: object | None = None          # llm.Client with an embedding model, for semantic search
    live: Callable[[], dict] | None = None  # the running service's live state, for status
    clip: object | None = None              # llm.Client with an image+text model (NV-CLIP), for visual search


@dataclass
class Query:
    t0: float
    t1: float
    period: str
    cameras: list[str] = field(default_factory=list)
    zones: list[str] = field(default_factory=list)       # empty: the whole frame
    labels: list[str] = field(default_factory=list)      # site classes
    raw_labels: list[str] = field(default_factory=list)  # detector labels
    flags: list[str] = field(default_factory=list)       # crawl night loiter restricted crossed: all must hold
    include_rejected: bool = False
    any_zone: bool = False   # no zone given, but the flag lives on zone visits (restricted, loiter): all zones

    def where(self) -> tuple[str, list]:
        w, p = ["t_start >= ?", "t_start < ?"], [self.t0, self.t1]
        if self.zones:
            w.append(f"zone IN ({','.join('?' * len(self.zones))})")
            p += self.zones
        elif not self.any_zone:
            w.append("zone = ?")
            p.append(FRAME)
        for col, vals in (("cam", self.cameras), ("label", self.labels), ("raw_label", self.raw_labels)):
            if vals:
                w.append(f"{col} IN ({','.join('?' * len(vals))})")
                p += vals
        for f in self.flags:
            if f == "crossed":
                w.append("flags LIKE '% crossed:%'")
            elif f.startswith("crossed:"):
                w.append("flags LIKE ?")
                p.append(f"% {f} %")
            else:
                w.append("(flags LIKE ? OR reasons LIKE ?)")
                p += [f"% {f} %", f"% {f} %"]
        if not self.include_rejected:
            w.append("(verified IS NULL OR verified = 1)")
        return " AND ".join(w), p

    def distinct(self) -> str:
        """What one sighting is. Over several zones one object may be in two at once: count it once."""
        several = len(self.zones) > 1 or self.any_zone
        return "COUNT(DISTINCT cam || ':' || track || ':' || label)" if several else "COUNT(*)"

    def describe(self) -> dict:
        d = {"period": self.period}
        for k in ("cameras", "zones", "labels", "raw_labels", "flags"):
            if getattr(self, k):
                d[k] = getattr(self, k)
        return d


def build_query(ctx: Ctx, args: dict, prev: bool = False) -> Query:
    """Tool arguments (from the parser or an LLM) to a Query. Names are checked against the site."""
    per = intent.parse_period(str(args.get("period", "")), ctx.now(), ctx.site.rules.night)
    t0, t1, label = (per.prev[0], per.prev[1], per.prev_label) if prev else (per.t0, per.t1, per.label)
    if not per.explicit and args.get("all_time_default"):  # search: no time phrase means all of history
        t0, t1, label = 0.0, ctx.now() + 1, "all time"
    if args.get("t0") is not None and args.get("t1") is not None and not prev:
        t0, t1, label = float(args["t0"]), float(args["t1"]), "the requested range"
    cams = {c.name for c in ctx.site.cameras}
    zones = set(ctx.site.zone_names())
    classes = set(ctx.site.classes.values())

    def pick(key: str, valid: set[str], resolve: Callable[[str], list[str]]) -> list[str]:
        out: list[str] = []
        for v in args.get(key) or []:
            v = str(v)
            out += [v] if v in valid else resolve(v)
        return sorted(set(out))

    q = Query(
        t0, t1, label,
        cameras=pick("cameras", cams, lambda v: intent.cameras_in(v, ctx.site)),
        zones=pick("zones", zones, lambda v: intent.zones_in(v, ctx.site)),
        labels=pick("labels", classes, lambda v: intent.subjects_in(v, ctx.site)[0]),
        raw_labels=pick("raw_labels", set(ctx.site.classes), lambda v: intent.subjects_in(v, ctx.site)[1]),
        flags=[f for f in args.get("flags") or [] if f in intent.FLAG_WORDS or (
            f.startswith("crossed:") and f[8:] in {ln.name for c in ctx.site.cameras for ln in c.lines})],
        include_rejected=bool(args.get("include_rejected", False)),
    )
    zone_flags = {"restricted", "loiter"} & set(q.flags) if any(c.zones for c in ctx.site.cameras) else set()
    q.any_zone = not q.zones and bool(zone_flags or args.get("alerts_only"))
    return q


def _count(ctx: Ctx, q: Query) -> tuple[int, dict[str, dict[str, int]]]:
    w, p = q.where()
    s = ctx.store
    n = s.query(f"SELECT {q.distinct()} AS n FROM events WHERE {w}", p)[0]["n"]
    by = {}
    for col in ("label", "cam", "zone"):
        rows = s.query(f"SELECT {col} AS k, {q.distinct()} AS n FROM events WHERE {w} GROUP BY {col} ORDER BY n DESC",
                       p)
        by[col] = {r["k"]: r["n"] for r in rows}
    return n, by


def count(ctx: Ctx, **args) -> dict:
    q = build_query(ctx, args)
    n, by = _count(ctx, q)
    w, p = q.where()
    rejected = 0
    if not q.include_rejected:
        q2 = Query(**{**q.__dict__, "include_rejected": True})  # same filters, rejected rows visible
        w2, p2 = q2.where()
        rejected = ctx.store.query(f"SELECT COUNT(*) AS n FROM events WHERE {w2} AND verified = 0", p2)[0]["n"]
    return {"tool": "count", "query": q.describe(), "count": n, "by_label": by["label"], "by_camera": by["cam"],
            "by_zone": by["zone"], "false_alarms_excluded": rejected}


def compare(ctx: Ctx, **args) -> dict:
    a, b = build_query(ctx, args), build_query(ctx, args, prev=True)
    na, by = _count(ctx, a)
    nb, _ = _count(ctx, b)
    pct = None if nb == 0 else round(100.0 * (na - nb) / nb)
    ea, eb = max(a.t1 - a.t0, 1.0), max(b.t1 - b.t0, 1.0)
    pv = rate_change_p(na, nb, ea / (ea + eb))
    return {"tool": "compare", "query": a.describe(), "count": na, "previous_period": b.period,
            "previous_count": nb, "delta": na - nb, "pct": pct, "p_value": round(pv, 3),
            "significant": pv < 0.05, "by_label": by["label"]}


def rate_change_p(a: int, b: int, share: float = 0.5) -> float:
    """Two-sided p-value that counts a and b come from the same Poisson rate (exact conditional binomial test:
    given a+b events, each falls in period A with probability share). Small: the change is unlikely to be chance."""
    import math
    n = a + b
    if n == 0:
        return 1.0
    share = min(max(share, 1e-9), 1 - 1e-9)

    def lp(k: int) -> float:
        return (math.lgamma(n + 1) - math.lgamma(k + 1) - math.lgamma(n - k + 1) + k * math.log(share)
                + (n - k) * math.log(1 - share))
    obs = lp(a)
    return min(1.0, sum(math.exp(lp(k)) for k in range(n + 1) if lp(k) <= obs + 1e-9))


def busiest_hours(ctx: Ctx, top: int = 3, **args) -> dict:
    q = build_query(ctx, args)
    w, p = q.where()
    rows = ctx.store.query(
        f"SELECT CAST(strftime('%H', t_start, 'unixepoch', 'localtime') AS INTEGER) AS h, {q.distinct()} AS n "
        f"FROM events WHERE {w} GROUP BY h ORDER BY n DESC, h LIMIT ?", [*p, int(top)])
    total, _ = _count(ctx, q)
    return {"tool": "busiest_hours", "query": q.describe(), "total": total,
            "hours": [{"hour": r["h"], "count": r["n"]} for r in rows]}


EVENT_FIELDS = ("id", "cam", "zone", "label", "raw_label", "t_start", "dur", "flags", "reasons", "severity",
                "max_score", "min_dist", "caption", "verified", "clip")


def event_brief(r) -> dict:
    d = row_dict(r) if not isinstance(r, dict) else r
    out = {k: d[k] for k in EVENT_FIELDS if k in d}
    out["dur"] = round(out.get("dur", 0.0), 1)
    if out.get("max_score") is not None:
        out["max_score"] = round(out["max_score"], 2)
    return out


def list_events(ctx: Ctx, limit: int = 10, order: str = "severity", **args) -> dict:
    q = build_query(ctx, args)
    w, p = q.where()
    if args.get("alerts_only"):
        w += " AND severity > 0"
    by = "severity DESC, t_start DESC" if order == "severity" else "t_start DESC"
    total = ctx.store.query(f"SELECT COUNT(*) AS n FROM events WHERE {w}", p)[0]["n"]
    rows = ctx.store.query(f"SELECT * FROM events WHERE {w} ORDER BY {by} LIMIT ?", [*p, max(1, min(int(limit), 100))])
    return {"tool": "list_events", "query": q.describe(), "total": total, "events": [event_brief(r) for r in rows]}


def status(ctx: Ctx, **_) -> dict:
    now = ctx.now()
    cams = []
    for c in ctx.site.cameras:
        last = ctx.store.query("SELECT MAX(t_end) AS t FROM events WHERE cam=?", (c.name,))[0]["t"]
        hour = ctx.store.query("SELECT COUNT(*) AS n FROM events WHERE cam=? AND zone=? AND t_start>=?",
                               (c.name, FRAME, now - 3600))[0]["n"]
        alerts = ctx.store.query("SELECT COUNT(*) AS n FROM events WHERE cam=? AND severity>0 AND t_start>=? "
                                 "AND (verified IS NULL OR verified=1)", (c.name, now - 86400))[0]["n"]
        cams.append({"camera": c.name, "last_event_s_ago": None if last is None else round(now - last),
                     "sightings_last_hour": hour, "alerts_last_24h": alerts})
    out = {"tool": "status", "site": ctx.site.name, "cameras": cams}
    if ctx.live:
        out["live"] = ctx.live()
    return out


def search(ctx: Ctx, text: str = "", limit: int = 5, **args) -> dict:
    from . import semantic
    return semantic.search(ctx, text or str(args.get("period", "")), limit=limit, **args)


def anomalies(ctx: Ctx, **args) -> dict:
    from . import anomaly
    return anomaly.anomalies(ctx, **args)


TOOLS: dict[str, Callable[..., dict]] = {
    "count": count, "compare": compare, "busiest_hours": busiest_hours, "list_events": list_events,
    "search": search, "anomalies": anomalies, "status": status,
}


def call(ctx: Ctx, name: str, args: dict) -> dict:
    fn = TOOLS.get(name)
    if fn is None:
        return {"tool": name, "error": f"unknown tool {name!r}; tools: {', '.join(TOOLS)}"}
    allowed = {"period", "t0", "t1", "cameras", "zones", "labels", "raw_labels", "flags", "include_rejected",
               "limit", "order", "top", "text", "alerts_only", "min_count"}
    clean = {k: v for k, v in (args or {}).items() if k in allowed}
    try:
        return fn(ctx, **clean)
    except (ValueError, TypeError) as e:
        return {"tool": name, "error": str(e)}


# OpenAI-style function specs for an LLM that plans tool calls. Kept small: a 1-4B model on the edge follows a
# short schema far better than a long one.
_FILTERS = {
    "period": {"type": "string", "description": "time phrase: 'today', 'last night', 'this week', "
                                                "'last 6 hours', 'between 18 and 22', 'yesterday'"},
    "cameras": {"type": "array", "items": {"type": "string"}},
    "zones": {"type": "array", "items": {"type": "string"}, "description": "zone names; omit for the whole frame"},
    "labels": {"type": "array", "items": {"type": "string", "enum": ["person", "vehicle", "wildlife"]}},
    "flags": {"type": "array", "items": {"type": "string",
                                         "enum": ["crawl", "night", "loiter", "restricted", "crossed"]}},
}


def specs(site: Site) -> list[dict]:
    f = {k: dict(v) for k, v in _FILTERS.items()}
    f["cameras"]["items"] = {"type": "string", "enum": [c.name for c in site.cameras]}
    if site.zone_names():
        f["zones"]["items"] = {"type": "string", "enum": site.zone_names()}
    labels = sorted(set(site.classes.values()))
    f["labels"]["items"] = {"type": "string", "enum": labels}

    def fn(name, desc, extra=None):
        props = {**f, **(extra or {})}
        return {"type": "function", "function": {"name": name, "description": desc,
                                                 "parameters": {"type": "object", "properties": props}}}

    return [
        fn("count", "Number of sightings matching the filters."),
        fn("compare", "Sightings in the period vs the period before it (delta and percent)."),
        fn("busiest_hours", "Hours of the day with the most sightings."),
        fn("list_events", "The events themselves, most severe first, with clip links.",
           {"alerts_only": {"type": "boolean"}, "limit": {"type": "integer"}}),
        fn("search", "Events described like the text (attributes such as colour come from VLM captions).",
           {"text": {"type": "string"}}),
        fn("anomalies", "Counts far above the usual for that hour, and classes never seen before on a camera."),
        {"type": "function", "function": {"name": "status", "description": "Cameras and recent activity.",
                                          "parameters": {"type": "object", "properties": {}}}},
    ]
