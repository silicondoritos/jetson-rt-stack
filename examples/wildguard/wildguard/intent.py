"""Questions to tool calls, without a model.

The rule-based parser covers the questions a ranger actually asks over a
radio link ("how many vehicles in sector 4 this week, compared to last?",
"anyone crawling near the fence last night?"). An LLM, when configured, does
the same job for free-form phrasing by emitting the same tool calls; the
resolvers here (periods, cameras, zones, subjects) serve both paths, so a
period means the same thing whichever one parsed it.
"""
from __future__ import annotations

import re
import time
from dataclasses import dataclass, field

from .config import COCO80, Site

DAY = 86400.0

SUBJECTS = {
    "person": "person people persons someone somebody anyone anybody human humans man men woman women intruder "
              "intruders poacher poachers trespasser trespassers walker walkers",
    "vehicle": "vehicle vehicles car cars truck trucks pickup pickups bakkie bakkies motorbike motorbikes "
               "motorcycle motorcycles bike bikes bus buses van vans 4x4 jeep jeeps",
    "wildlife": "animal animals wildlife elephant elephants rhino rhinos lion lions dog dogs cat cats bird birds "
                "horse horses cow cows cattle sheep zebra zebras giraffe giraffes bear bears deer antelope",
}
FLAG_WORDS = {
    "crawl": r"\bcrawl\w*|\bprone\b|\bon (?:the )?ground\b|\bcreep\w*",
    "night": r"\bat night\b|\bnight\w*\b|\bafter dark\b",
    "loiter": r"\bloiter\w*|\bling\w*|\bhanging around\b|\bstay\w* (?:long|a while)\b",
    "restricted": r"\brestricted\b|\bno[- ]go\b|\bforbidden\b",
    "crossed": r"\bcross\w*|\bbreach\w*|\bjump\w* the fence\b",
}
PERIMETER = r"\bfence\w*|\bperimeter\b|\bwire\b|\bboundary\b|\bborder\b"


def _norm(s: str) -> str:
    return re.sub(r"[\s_\-]+", " ", s.lower()).strip()


# --- periods -------------------------------------------------------------------------------------------------

@dataclass
class Period:
    t0: float
    t1: float
    label: str
    prev: tuple[float, float] = (0.0, 0.0)   # the period to compare against
    prev_label: str = ""
    explicit: bool = True                    # False: no time phrase in the text, this is the default window


def _midnight(ts: float) -> float:
    lt = time.localtime(ts)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, 0, 0, 0, 0, 0, -1))


def _at(day0: float, hhmm_min: int) -> float:
    lt = time.localtime(day0)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, hhmm_min // 60, hhmm_min % 60, 0, 0, 0, -1))


def _shift_days(ts: float, days: int) -> float:
    """Same local wall-clock time `days` later (DST-safe)."""
    lt = time.localtime(ts)
    return time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday + days, lt.tm_hour, lt.tm_min, lt.tm_sec, 0, 0, -1))


def _hour(s: str, ampm: str | None) -> int:
    h, _, m = s.partition(":")
    h_i, m_i = int(h), int(m or 0)
    if ampm:
        h_i = h_i % 12 + (12 if ampm.lower().startswith("p") else 0)
    return h_i * 60 + m_i


UNITS = {"min": 60, "minute": 60, "minutes": 60, "mins": 60, "hour": 3600, "hours": 3600, "hr": 3600, "hrs": 3600,
         "h": 3600, "day": DAY, "days": DAY, "week": 7 * DAY, "weeks": 7 * DAY}
WORDNUM = {"a": 1, "an": 1, "one": 1, "two": 2, "three": 3, "four": 4, "five": 5, "six": 6, "twelve": 12,
           "24": 24, "few": 3, "couple of": 2}


def parse_period(text: str, now: float, night: tuple[str, str] = ("19:00", "06:00")) -> Period:
    """Resolve a time phrase relative to `now` (local time). Default: the last 24 hours."""
    q = text.lower()
    today = _midnight(now)
    n0 = int(night[0][:2]) * 60 + int(night[0][3:])
    n1 = int(night[1][:2]) * 60 + int(night[1][3:])

    # "this week compared to last week" is about this week: the current period wins
    if "this week" in q:
        mon = _shift_days(today, -time.localtime(now).tm_wday)
        return Period(mon, now, "this week", (_shift_days(mon, -7), _shift_days(now, -7)),
                      "the same days last week")
    if "this month" in q:
        lt = time.localtime(now)
        a = time.mktime((lt.tm_year, lt.tm_mon, 1, 0, 0, 0, 0, 0, -1))
        b = time.mktime((lt.tm_year, lt.tm_mon - 1, 1, 0, 0, 0, 0, 0, -1))
        return Period(a, now, "this month", (b, b + (now - a)), "the same days last month")
    if re.search(r"\btonight\b|\bthis evening\b", q):
        start = _at(today, n0) if now >= _at(today, n0) else _at(_shift_days(today, -1), n0)
        return Period(start, now, "tonight", (_shift_days(start, -1), _shift_days(now, -1)), "last night")

    m = re.search(r"\b(?:last|past|previous)\s+(\d+|a|an|one|two|three|four|five|six|twelve|few|couple of)?\s*"
                  r"(minutes?|mins?|hours?|hrs?|h|days?|weeks?)\b", q)
    if m and not (m.group(1) is None and m.group(2).startswith("week")):  # "last week" is the calendar week
        k = m.group(1) or "1"
        n = int(k) if k.isdigit() else WORDNUM.get(k, 1)
        span = n * UNITS[m.group(2)]
        unit = m.group(2).rstrip("s")
        label = f"the last {n} {unit}s" if n != 1 else f"the last {unit}"
        return Period(now - span, now, label, (now - 2 * span, now - span), f"the {n} {unit}s before" if n != 1
                      else f"the {unit} before")

    m = re.search(r"\bbetween\s+(\d{1,2}(?::\d\d)?)\s*(am|pm)?\s+and\s+(\d{1,2}(?::\d\d)?)\s*(am|pm)?", q)
    if m:
        a = _hour(m.group(1), m.group(2) or m.group(4))
        b = _hour(m.group(3), m.group(4))
        base = today if "yesterday" not in q else _shift_days(today, -1)
        t0, t1 = _at(base, a), _at(base, b)
        if t1 <= t0:  # 22 to 4: across midnight
            t1 = _at(_shift_days(base, 1), b)
        if t0 > now:  # a range later today: the same range yesterday
            t0, t1 = _shift_days(t0, -1), _shift_days(t1, -1)
        lt = time.strftime
        label = f"{lt('%a %H:%M', time.localtime(t0))} to {lt('%H:%M', time.localtime(t1))}"
        return Period(t0, min(t1, now), label, (_shift_days(t0, -1), _shift_days(min(t1, now), -1)),
                      "the same hours the day before")

    m = re.search(r"\bsince\s+(\d{1,2}(?::\d\d)?)\s*(am|pm)?", q)
    if m:
        t0 = _at(today, _hour(m.group(1), m.group(2)))
        if t0 > now:
            t0 = _shift_days(t0, -1)
        return Period(t0, now, f"since {time.strftime('%H:%M', time.localtime(t0))}",
                      (_shift_days(t0, -1), _shift_days(now, -1)), "the same hours the day before")

    if "today" in q or "this morning" in q:
        return Period(today, now, "today", (_shift_days(today, -1), _shift_days(now, -1)), "yesterday")
    if re.search(r"\b(last|yester)\s*night\b|\bovernight\b", q):
        end = _at(today, n1) if now >= _at(today, n1) else _at(_shift_days(today, -1), n1)
        start = _at(_shift_days(_midnight(end), -1 if n0 > n1 else 0), n0)
        return Period(start, end, "last night", (_shift_days(start, -1), _shift_days(end, -1)), "the night before")
    if "yesterday" in q:
        y = _shift_days(today, -1)
        return Period(y, today, "yesterday", (_shift_days(y, -1), y), "the day before")
    if "last week" in q or "previous week" in q:
        mon = _shift_days(today, -time.localtime(now).tm_wday)
        a = _shift_days(mon, -7)
        return Period(a, mon, "last week", (_shift_days(a, -7), a), "the week before")
    return Period(now - DAY, now, "the last 24 hours", (now - 2 * DAY, now - DAY), "the 24 hours before",
                  explicit=False)


# --- names ---------------------------------------------------------------------------------------------------

def _pattern(name: str) -> str:
    toks = [re.escape(t) for t in _norm(name).split()]
    return r"\b" + r"[\s_\-]*".join(toks) + r"\b"


def cameras_in(q: str, site: Site) -> list[str]:
    out = []
    ql = q.lower()
    for c in site.cameras:
        pats = [_pattern(c.name)]
        m = re.fullmatch(r"(?:cam|camera|c)[\s_\-]*(\d+)", c.name.lower())
        if m:
            pats.append(rf"\b(?:cam|camera|c)[\s_\-#]*{m.group(1)}\b")
        if any(re.search(p, ql) for p in pats):
            out.append(c.name)
    return out


def zones_in(q: str, site: Site) -> list[str]:
    ql = q.lower()
    names = {z.name for c in site.cameras for z in c.zones if re.search(_pattern(z.name), ql)}
    names |= {z.name for c in site.cameras for z in c.zones for t in z.tags if re.search(_pattern(t), ql)}
    if re.search(PERIMETER, ql):
        names |= {z.name for c in site.cameras for z in c.zones if z.perimeter}
    return sorted(names)


def subjects_in(q: str, site: Site) -> tuple[list[str], list[str]]:
    """(site classes, detector labels) named in the question. 'trucks' is a detector label; 'vehicles' a class."""
    words = set(re.findall(r"[a-z0-9]+", q.lower()))
    raw = sorted({w.rstrip("s") for w in words if w.rstrip("s") in COCO80 and w.rstrip("s") in site.classes}
                 | {w for w in words if w in COCO80 and w in site.classes})
    labels = sorted({cls for cls, syn in SUBJECTS.items() if words & set(syn.split())}
                    | {site.classes[r] for r in raw})
    site_classes = set(site.classes.values())
    labels += sorted(w for w in words if w in site_classes and w not in labels)
    generic = {"person", "vehicle", "wildlife"}
    raw = [r for r in raw if r not in generic and site.classes.get(r) != r]
    return labels, raw


def lines_in(q: str, site: Site) -> list[str]:
    ql = q.lower()
    return sorted({ln.name for c in site.cameras for ln in c.lines if re.search(_pattern(ln.name), ql)})


def flags_in(q: str, site: Site | None = None) -> list[str]:
    """Flags named in the question. 'crossed the gate', with a line called gate: crossed:gate."""
    ql = q.lower()
    out = sorted(f for f, p in FLAG_WORDS.items() if re.search(p, ql))
    if "crossed" in out and site is not None:
        named = lines_in(q, site)
        if len(named) == 1:
            out = sorted([f for f in out if f != "crossed"] + [f"crossed:{named[0]}"])
    return out


# --- intent --------------------------------------------------------------------------------------------------

@dataclass
class Intent:
    tool: str
    args: dict = field(default_factory=dict)


SEARCHY = re.compile(r"\b(find|search|look(?:ing)? for|like|similar|resembl\w*|wearing|colou?r\w*|white|black|"
                     r"red|blue|green|grey|gray|silver|carrying|with a|with an)\b")


def parse(question: str, site: Site) -> Intent:
    q = question.lower().strip()
    args: dict = {"period": q}
    cams, zones = cameras_in(q, site), zones_in(q, site)
    labels, raw = subjects_in(q, site)
    flags = flags_in(q, site)
    if any(f.startswith("crossed:") for f in flags):  # the line is the place; its name is not also a zone filter
        line = next(f for f in flags if f.startswith("crossed:")).split(":", 1)[1]
        zones = [z for z in zones if not re.search(_pattern(line), " ".join(
            t for c in site.cameras for zz in c.zones if zz.name == z for t in zz.tags))]
    if cams:
        args["cameras"] = cams
    if zones:
        args["zones"] = zones
    if labels:
        args["labels"] = labels
    if raw:
        args["raw_labels"] = raw
    if flags:
        args["flags"] = flags

    if re.search(r"\b(status|health|online|offline|alive|cameras? (?:are )?(?:up|working))\b", q) and not labels:
        return Intent("status", {})
    if re.search(r"\b(unusual|anomal\w*|abnormal|strange|odd|weird|out of the ordinary|suspicious activity)\b", q):
        return Intent("anomalies", {"period": q})
    if re.search(r"\b(more|less|fewer|increase\w*|decrease\w*|trend\w*|compared?|versus|vs\.?|than usual|"
                 r"up or down|change\w*)\b", q):
        return Intent("compare", args)
    if re.search(r"\b(busiest|peak|what time|which hours?|when do|when does|most active)\b", q):
        return Intent("busiest_hours", args)
    if re.search(r"\bhow many\b|\bcount\b|\bnumber of\b|\bhow often\b|\btotal\b", q):
        return Intent("count", args)
    if SEARCHY.search(q) or re.search(r"\bsuspicious\b", q):
        args["text"] = question
        return Intent("search", args)
    return Intent("list_events", args)
