"""Tool results to words: a full sentence for a screen, a short line for a radio.

These templates are the fallback whenever an LLM is absent or its prose
fails the grounding check, so they have to be good on their own.
"""
from __future__ import annotations

import time

_PLURAL = {"person": "people", "wildlife": "wildlife sightings", "vehicle": "vehicles"}


def plural(label: str, n: int) -> str:
    if n == 1:
        return label
    return _PLURAL.get(label, label if label.endswith("s") else label + "s")


def when(ts: float, now: float | None = None) -> str:
    now = time.time() if now is None else now
    lt, ln = time.localtime(ts), time.localtime(now)
    if (lt.tm_year, lt.tm_yday) == (ln.tm_year, ln.tm_yday):
        return time.strftime("%H:%M", lt)
    if now - ts < 6 * 86400:
        return time.strftime("%a %H:%M", lt)
    return time.strftime("%b %d %H:%M", lt)


def span(s: float) -> str:
    s = float(s)
    return f"{s:.0f} s" if s < 90 else f"{s / 60:.0f} min" if s < 5400 else f"{s / 3600:.1f} h" if s < 172800 \
        else f"{s / 86400:.0f} days"


def _subject(q: dict) -> str:
    raw = q.get("raw_labels") or []
    labels = q.get("labels") or []
    s = " or ".join(raw or labels) or "object"
    return s


def _where(q: dict) -> str:
    parts = []
    if q.get("zones"):
        parts.append("in " + ", ".join(q["zones"]))
    if q.get("cameras"):
        parts.append("on " + ", ".join(q["cameras"]))
    return (" " + " ".join(parts)) if parts else ""


def _flags(q: dict) -> str:
    words = {"crawl": "crawling", "night": "at night", "loiter": "loitering", "restricted": "in restricted zones",
             "crossed": "crossing a line"}
    return "".join(" " + (words[f] if f in words else f"crossing {f[8:]}" if f.startswith("crossed:") else f)
                   for f in q.get("flags") or [])


def _ev(e: dict, now: float | None) -> str:
    what = e["raw_label"] if e.get("raw_label") and e["raw_label"] != e["label"] else e["label"]
    tags = [r.replace("line:", "crossed ") for r in e.get("reasons") or []]
    tags += [f for f in e.get("flags") or [] if f == "crawl" and "crawl" not in tags]
    s = f"{when(e['t_start'], now)} {what} {('in ' + e['zone']) if e['zone'] != 'frame' else 'in view'} on {e['cam']}"
    s += f", {e['dur']:.0f} s"
    if tags:
        s += " [" + ", ".join(sorted(set(tags))) + "]"
    if e.get("verified") == 1:
        s += " (verified" + (f": {e['caption']}" if e.get("caption") else "") + ")"
    elif e.get("caption"):
        s += f" ({e['caption']})"
    return s


def render(r: dict, now: float | None = None) -> str:
    if "error" in r:
        return f"Could not answer: {r['error']}"
    q = r.get("query", {})
    t = r.get("tool")
    subj, where, flags, per = _subject(q), _where(q), _flags(q), q.get("period", "")
    if t == "count":
        n = r["count"]
        noun = plural(subj, n) if subj != "object" else ("sighting" if n == 1 else "sightings")
        s = f"{n} {noun}{flags}{where} {per}."
        if len(r.get("by_label", {})) > 1:
            s += " By class: " + ", ".join(f"{k} {v}" for k, v in r["by_label"].items()) + "."
        if len(r.get("by_camera", {})) > 1:
            s += " By camera: " + ", ".join(f"{k} {v}" for k, v in r["by_camera"].items()) + "."
        if r.get("false_alarms_excluded"):
            k = r["false_alarms_excluded"]
            s += f" ({k} rejected as {'a false alarm' if k == 1 else 'false alarms'} by the verifier, not counted.)"
        return s
    if t == "compare":
        a, b = r["count"], r["previous_count"]
        what = plural(subj, a) if subj != "object" else "sightings"
        if r["pct"] is None:
            trend = f"none in {r['previous_period']}" if b == 0 else ""
            return f"{a} {what}{flags}{where} {per}; {trend}."
        word = "up" if a > b else "down" if a < b else "unchanged"
        pct = f" {abs(r['pct'])}%" if a != b else ""
        s = f"{a} {what}{flags}{where} {per}, {word}{pct} from {b} in {r['previous_period']}"
        if a != b and "p_value" in r:
            s += (f" (p={r['p_value']:.2g}: unlikely to be chance)" if r["significant"]
                  else f" (p={r['p_value']:.2g}: within normal variation)")
        return s + "."
    if t == "busiest_hours":
        if not r["hours"]:
            return f"No {plural(subj, 2) if subj != 'object' else 'sightings'}{where} {per}."
        hs = ", ".join(f"{h['hour']:02d}:00 ({h['count']})" for h in r["hours"])
        return f"Busiest hours{where} {per}: {hs}, of {r['total']} sightings."
    if t in ("list_events", "search"):
        evs = r.get("events", [])
        if not evs:
            return f"Nothing{flags}{where} {per}." if t == "list_events" else f"No events like \"{r.get('text', '')}\"."
        noun = plural(subj, r["total"]) if subj != "object" else ("event" if r["total"] == 1 else "events")
        head = (f"{r['total']} {noun}{flags}{where} {per}" if t == "list_events"
                else f"Closest matches for \"{r.get('text', '')}\"")
        shown = f", top {len(evs)}" if t == "list_events" and r["total"] > len(evs) else ""
        return head + shown + ":\n" + "\n".join("- " + _ev(e, now) for e in evs)
    if t == "anomalies":
        items = r.get("anomalies", [])
        if r.get("note"):
            return r["note"]
        if not items:
            return f"Nothing unusual {per}: every camera, zone and class within its usual range."
        lines = []
        for a in items:
            if a["kind"] == "new":
                lines.append(f"- first {a['label']} ever seen on {a['cam']} ({when(a['t'], now)})")
            else:
                lines.append(f"- {a['count']} {plural(a['label'], a['count'])} on {a['cam']} at {a['hour']:02d}:00, "
                             f"usually {a['expected']:.1f} (p={a['p']:.0e})")
        return f"Unusual {per}:\n" + "\n".join(lines)
    if t == "status":
        lines = []
        for c in r["cameras"]:
            ago = "no events yet" if c["last_event_s_ago"] is None else f"last event {span(c['last_event_s_ago'])} ago"
            lines.append(f"- {c['camera']}: {ago}, {c['sightings_last_hour']} sightings last hour, "
                         f"{c['alerts_last_24h']} alerts in 24 h")
        live = r.get("live")
        if live:
            lines.append(f"- live: {live.get('open_visits', 0)} objects in view, verifier queue "
                         f"{live.get('verify_queue', 0)}, radio budget {live.get('lora_budget_pct', 100):.0f}% left")
        return f"{r['site']}:\n" + "\n".join(lines)
    return str(r)


def short(r: dict, now: float | None = None, limit: int = 60) -> str:
    """One line for the radio. Numbers first, no articles."""
    if "error" in r:
        return "ERR " + r["error"][: limit - 4]
    t, q = r.get("tool"), r.get("query", {})
    subj = _subject(q)
    subj = "" if subj == "object" else subj[:4].upper() + " "
    z = ("/".join(q.get("zones") or q.get("cameras") or []))[:12]
    z = f" {z}" if z else ""
    if t == "count":
        s = f"{r['count']} {subj}{z}".strip()
    elif t == "compare":
        pct = "new" if r["pct"] is None else f"{r['pct']:+d}%"
        s = f"{r['count']} {subj}{z} {pct} vs {r['previous_count']}" + ("" if r.get("significant", True) else " ns")
    elif t == "busiest_hours":
        s = "peak " + " ".join(f"{h['hour']:02d}h:{h['count']}" for h in r["hours"]) if r["hours"] else "none"
    elif t in ("list_events", "search"):
        evs = r.get("events", [])
        if not evs:
            s = "none"
        else:
            e = evs[0]
            s = f"{r.get('total', len(evs))}x; {when(e['t_start'], now)} {e['label'][:4].upper()} {e['zone'][:11]} " \
                f"{e['cam']}" + (" V" if e.get("verified") == 1 else "")
    elif t == "anomalies":
        a = r.get("anomalies", [])
        s = "no baseline yet" if r.get("note") else "normal" if not a else f"{len(a)} unusual; " + (
            f"{a[0]['count']} {a[0]['label'][:4].upper()} {a[0]['cam']} {a[0]['hour']:02d}h" if a[0]["kind"] == "rate"
            else f"new {a[0]['label']} {a[0]['cam']}")
    elif t == "status":
        s = " ".join(f"{c['camera']}:{c['sightings_last_hour']}" for c in r["cameras"])
    else:
        s = "?"
    s = " ".join(s.split())
    return s if len(s) <= limit else s[: limit - 1] + "~"
