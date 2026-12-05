"""Search events by description.

Up to three ranked lists, merged by reciprocal-rank fusion:
  - SQLite FTS5 (BM25) over each event's text, with the query expanded by a
    small concept table ("suspicious" means crawling, loitering, restricted
    zone, night, line crossing). Always available, no model.
  - Text embeddings from an OpenAI-compatible endpoint (an NVIDIA embedding
    NIM, or any sentence-embedding server): cosine similarity over the events
    the filters leave. Captures paraphrase the concept table does not.
  - Image embeddings (NV-CLIP or another CLIP-style model): each object's
    crop is embedded when it is first seen; the question is embedded with the
    same model's text side. Finds what the detector cannot name ("white
    pickup", "carrying a long object") on events no VLM ever looked at.

Without image embeddings, attributes the detector cannot see are findable only
once the VLM verifier has captioned the event (the caption is indexed text).
"""
from __future__ import annotations

import re

from . import intent, tools

STOP = set("""a an the any anything some someone somebody of in on at to from by for with was were is are be been
there their this that these those show me find search look looking like did do does we you i see seen saw get got
have has had all every last past previous yesterday today tonight night week weeks day days hour hours minute
minutes since between and or not near around camera cam zone please what which who where when how many much
""".split())

CONCEPTS = {
    "suspicious": "crawl loiter restricted night crossed",
    "suspect": "crawl loiter restricted night crossed",
    "sneak": "crawl night", "sneaking": "crawl night", "creeping": "crawl night", "hiding": "crawl loiter",
    "intruder": "person restricted crossed", "intrusion": "restricted crossed", "trespass": "restricted crossed",
    "poacher": "person night crawl restricted", "poachers": "person night crawl restricted",
    "fence": "perimeter crossed", "perimeter": "perimeter crossed", "breach": "crossed restricted",
    "lingering": "loiter", "waiting": "loiter", "parked": "loiter vehicle",
}
for cls, syn in intent.SUBJECTS.items():
    for w in syn.split():
        CONCEPTS.setdefault(w, cls)


def terms(text: str) -> list[str]:
    words = [w for w in re.findall(r"[a-z0-9]+", text.lower()) if w not in STOP and not w.isdigit()]
    out: list[str] = []
    for w in words:
        for t in [w, *CONCEPTS.get(w, "").split()]:
            if t not in out:
                out.append(t)
    return out


def _fts(ctx: tools.Ctx, ts: list[str], w: str, p: list, n: int) -> list[tuple[int, float]]:
    if not ts:
        return []
    if ctx.store.fts:
        match = " OR ".join(f"{t}*" for t in ts)
        rows = ctx.store.query(
            f"SELECT e.id AS id, bm25(events_fts) AS s FROM events_fts JOIN events e ON e.id = events_fts.rowid "
            f"WHERE events_fts MATCH ? AND {w} ORDER BY s, e.severity DESC, e.t_start DESC LIMIT ?", [match, *p, n])
        return [(r["id"], -r["s"]) for r in rows]
    hits = " + ".join("(text LIKE ?)" for _ in ts)
    rows = ctx.store.query(f"SELECT id, ({hits}) AS s FROM events e WHERE ({hits}) > 0 AND {w} "
                           f"ORDER BY s DESC, severity DESC, t_start DESC LIMIT ?",
                           [*(f"%{t}%" for t in ts), *(f"%{t}%" for t in ts), *p, n])
    return [(r["id"], float(r["s"])) for r in rows]


def _dense(ctx: tools.Ctx, client, text: str, w: str, p: list, n: int, input_type: str = "query",
           object_frames: bool = False) -> list[tuple[int, float]]:
    """Nearest events by vector among those the filters leave.
    object_frames: vectors live on each object's whole-frame visit (image crops), so map the filtered
    visits (perhaps zone visits) to their object's frame visit."""
    if client is None:
        return []
    ix = ctx.store.index(client.model)
    if not len(ix):
        return []
    if object_frames:
        sql = (f"SELECT DISTINCT f.id AS id FROM (SELECT cam, track, t_start, t_end FROM events e WHERE {w}) x "
               f"JOIN events f ON f.cam = x.cam AND f.track = x.track AND f.zone = 'frame' "
               f"AND f.t_start <= x.t_end AND f.t_end >= x.t_start")
    else:
        sql = f"SELECT id FROM events e WHERE {w}"
    cand = [r["id"] for r in ctx.store.query(sql, p)]
    if not cand:
        return []
    qv = client.embed([text], input_type=input_type)[0]
    return ctx.store.nearest(client.model, qv, cand, n)


VERBS = set("find search show list look any anyone anybody".split())


def visual_query(text: str) -> str:
    """CLIP text prompts work best as a caption: 'a photo of a white pickup'."""
    words = [w for w in re.findall(r"[a-z0-9]+", text.lower()) if w not in STOP and w not in VERBS]
    return "a photo of " + " ".join(words) if words else text


def search(ctx: tools.Ctx, text: str, limit: int = 5, **args) -> dict:
    args = {**args, "all_time_default": True}
    q = tools.build_query(ctx, args)
    ts = terms(text)
    # Search every zone (a 'restricted' reason lives on the zone visit), then keep one hit per object.
    q.any_zone = not q.zones
    w, p = q.where()
    n = max(limit * 8, 40)
    from . import llm
    lexical = _fts(ctx, ts, w, p, n)
    if lexical and lexical[0][1] > 0:  # BM25: drop weak tails (matched only a generic expansion like 'vehicle')
        lexical = [x for x in lexical if x[1] >= 0.5 * lexical[0][1]]
    dense = visual = []
    errors = []
    try:
        dense = _dense(ctx, ctx.embedder, text, w, p, n)
    except llm.Error as e:
        errors.append(f"embed: {e}")
    try:
        visual = _dense(ctx, ctx.clip, visual_query(text), w, p, n, input_type="", object_frames=True)
    except llm.Error as e:
        errors.append(f"clip: {e}")
    fused: dict[int, float] = {}
    for ranked in (lexical, dense, visual):
        for rank, (i, _) in enumerate(ranked):
            fused[i] = fused.get(i, 0.0) + 1.0 / (60 + rank)
    order = sorted(fused, key=lambda i: -fused[i])
    events, seen = [], set()
    for i in order:
        e = ctx.store.get(i)
        if e is None:
            continue
        key = (e["cam"], e["track"], e["label"])
        if key in seen:
            continue
        seen.add(key)
        events.append(tools.event_brief(e))
        if len(events) >= limit:
            break
    backend = "+".join(b for b, r in (("fts" if ctx.store.fts else "like", lexical), ("embeddings", dense),
                                      ("images", visual)) if r) or ("fts" if ctx.store.fts else "like")
    out = {"tool": "search", "query": q.describe(), "text": text, "terms": ts, "backend": backend,
           "total": len(events), "candidates": len(fused), "events": events}
    if errors:
        out["errors"] = errors
    return out
