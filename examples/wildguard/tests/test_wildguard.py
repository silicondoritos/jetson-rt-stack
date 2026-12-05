"""Unit tests: python -m unittest discover -s tests (from examples/wildguard)."""
from __future__ import annotations

import json
import math
import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(__file__))

from fakeai import FakeAI, images_in  # noqa: E402

from wildguard import (anomaly, answer, config, events, geometry, intent, llm, lora, semantic, service,  # noqa: E402
                       store, synth, tools, verify)

HERE = os.path.dirname(os.path.abspath(__file__))
EXAMPLE = os.path.join(HERE, "..", "site.example.toml")


def local(y, mo, d, h=0, mi=0):
    return time.mktime((y, mo, d, h, mi, 0, 0, 0, -1))


def site_dict(**rules):
    return {
        "site": {"name": "t", "relay": "http://relay:8080"},
        "rules": {"night": ["19:00", "06:00"], **rules},
        "camera": [
            {"name": "c1",
             "zone": [{"name": "sector-4", "polygon": [[0, 0.5], [1, 0.5], [1, 1], [0, 1]], "restricted": True},
                      {"name": "fence", "polygon": [[0, 0.9], [1, 0.9], [1, 1], [0, 1]], "perimeter": True}],
             "line": [{"name": "wire", "points": [[0.5, 0], [0.5, 1]]},
                      {"name": "count", "points": [[0.3, 0], [0.3, 1]], "alert": False}]},
            {"name": "c2"},
        ]}


def obj(tid, label, box, score=0.9, coast=False):
    return {"id": tid, "label": label, "score": score, "box": box, "coast": coast}


def walk(eb, cam, tid, label, t0, n, x0=0.1, dx=0.02, y=0.8, w=0.05, h=0.15, dt=0.1):
    """An object walking right along ground line y; returns all Changes merged."""
    allch = events.Changes()
    for i in range(n):
        x = x0 + i * dx
        ch = eb.feed(cam, {"w": 1000, "h": 1000, "objects": [obj(tid, label, [x, y - h, x + w, y])]}, t0 + i * dt)
        allch.promoted += ch.promoted
        allch.alerts += ch.alerts
    return allch


_STORES: list = []


def mk_store(*a, **kw) -> store.Store:
    st = store.Store(*a, **kw)
    _STORES.append(st)
    return st


DAY_T = local(2026, 12, 2, 12, 0)     # Wednesday noon: not night
NIGHT_T = local(2026, 12, 2, 23, 0)


class Geometry(unittest.TestCase):
    def test_inside(self):
        sq = [(0, 0), (1, 0), (1, 1), (0, 1)]
        self.assertTrue(geometry.inside((0.5, 0.5), sq))
        self.assertFalse(geometry.inside((1.5, 0.5), sq))
        tri = [(0, 0), (1, 0), (0, 1)]
        self.assertTrue(geometry.inside((0.2, 0.2), tri))
        self.assertFalse(geometry.inside((0.8, 0.8), tri))

    def test_crossing_direction_and_touch(self):
        a, b = (0.5, 0.0), (0.5, 1.0)
        self.assertNotEqual(geometry.crossing((0.4, 0.5), (0.6, 0.5), a, b), 0)
        self.assertEqual(geometry.crossing((0.4, 0.5), (0.6, 0.5), a, b),
                         -geometry.crossing((0.6, 0.5), (0.4, 0.5), a, b))
        self.assertEqual(geometry.crossing((0.4, 0.5), (0.5, 0.5), a, b), 0)   # touching is not crossing
        self.assertEqual(geometry.crossing((0.4, 1.5), (0.6, 1.5), a, b), 0)   # beyond the segment

    def test_anchor_is_bottom_centre(self):
        self.assertEqual(geometry.anchor([0.2, 0.1, 0.4, 0.9]), (0.30000000000000004, 0.9))


class Config(unittest.TestCase):
    def test_example_loads(self):
        if config._toml is None:
            self.skipTest("TOML needs Python 3.11+ or tomli")
        s = config.load(EXAMPLE)
        self.assertEqual([c.name for c in s.cameras], ["c1", "c2", "c3", "c4"])
        self.assertIn("sector-4", s.zone_names())
        self.assertFalse(s.camera("c1").night_alert)
        self.assertFalse(s.camera("c1").lines[0].alert)
        self.assertEqual(s.classes["pickup"], "vehicle")
        self.assertEqual(s.classes["truck"], "vehicle")

    def test_validation(self):
        with self.assertRaisesRegex(ValueError, "outside"):
            config.from_dict({"camera": [{"name": "a", "zone": [{"name": "z", "polygon": [[0, 0], [2, 0], [0, 1]]}]}]})
        with self.assertRaisesRegex(ValueError, "at least 3"):
            config.from_dict({"camera": [{"name": "a", "zone": [{"name": "z", "polygon": [[0, 0], [1, 0]]}]}]})
        with self.assertRaisesRegex(ValueError, "unknown keys"):
            config.from_dict({"rules": {"loiter": 5}})
        with self.assertRaisesRegex(ValueError, "unique"):
            config.from_dict({"camera": [{"name": "a"}, {"name": "a"}]})


class Events(unittest.TestCase):
    def setUp(self):
        self.site = config.from_dict(site_dict())
        self.eb = events.EventBuilder(self.site)

    def test_visits_alerts_and_close(self):
        ch = walk(self.eb, "c1", 1, "person", DAY_T, 30)   # 3 s, crosses x=0.3 and x=0.5, in sector-4
        reasons = sorted((a.reason, a.visit.zone) for a in ch.alerts)
        self.assertEqual(reasons, [("line:wire", "frame"), ("restricted", "sector-4")])  # counting line: no alert
        self.assertEqual({v.zone for v in ch.promoted}, {"frame", "sector-4"})
        frame = next(v for v in ch.promoted if v.zone == "frame")
        self.assertIn("crossed:count", frame.flags)
        self.assertIn("crossed:wire", frame.flags)
        self.assertNotIn("night", frame.flags)
        self.assertEqual(self.eb.tick(DAY_T + 3.5).closed, [])      # gone 0.6 s: still open
        closed = self.eb.tick(DAY_T + 6).closed
        self.assertEqual(len(closed), 2)
        self.assertTrue(all(v.closed for v in closed))
        self.assertAlmostEqual(frame.duration, 2.9, places=5)

    def test_short_visit_is_noise(self):
        ch = walk(self.eb, "c1", 2, "person", DAY_T, 5)   # 0.4 s
        self.assertEqual(ch.promoted, [])
        self.assertEqual(self.eb.tick(DAY_T + 10).closed, [])

    def test_crawl_by_aspect(self):
        ch = walk(self.eb, "c1", 3, "person", DAY_T, 20, x0=0.6, dx=0.005, w=0.2, h=0.06)
        self.assertIn("crawl", [a.reason for a in ch.alerts])
        upright = walk(events.EventBuilder(self.site), "c1", 4, "person", DAY_T, 20, x0=0.6, dx=0.005)
        self.assertNotIn("crawl", [a.reason for a in upright.alerts])

    def test_night_and_classes(self):
        ch = walk(self.eb, "c2", 5, "car", NIGHT_T, 20)      # COCO car -> vehicle, at night
        self.assertEqual(ch.promoted[0].label, "vehicle")
        self.assertEqual(ch.promoted[0].raw_label, "car")
        self.assertEqual([a.reason for a in ch.alerts], ["night"])
        dog = walk(self.eb, "c2", 6, "16", NIGHT_T, 20)       # class id without labels file: COCO 16 = dog
        self.assertEqual(dog.promoted[0].label, "wildlife")
        self.assertEqual(dog.alerts, [])                     # wildlife is not an alert class

    def test_loiter(self):
        s = config.from_dict(site_dict(loiter_s=5))
        eb = events.EventBuilder(s)
        ch = walk(eb, "c1", 7, "person", DAY_T, 70, x0=0.6, dx=0.0)   # 6.9 s standing still in sector-4
        self.assertIn(("loiter", "sector-4"), [(a.reason, a.visit.zone) for a in ch.alerts])

    def test_coasted_frames_extend_but_do_not_count(self):
        eb = self.eb
        for i in range(15):
            eb.feed("c2", {"objects": [obj(9, "person", [0.1, 0.1, 0.2, 0.4], coast=i >= 5)]}, DAY_T + i * 0.1)
        v = eb.visits[("c2", 9, "frame")]
        self.assertEqual(v.n, 5)
        self.assertAlmostEqual(v.duration, 1.4, places=5)

    def test_label_flip_closes_the_old_visit(self):
        walk(self.eb, "c2", 8, "car", DAY_T, 20)
        ch = self.eb.feed("c2", {"objects": [obj(8, "truck", [0.5, 0.6, 0.6, 0.8])]}, DAY_T + 2.0)
        self.assertEqual([(v.raw_label, v.closed) for v in ch.closed], [])            # car -> truck: both vehicle
        ch = self.eb.feed("c2", {"objects": [obj(8, "dog", [0.5, 0.6, 0.6, 0.8])]}, DAY_T + 2.1)
        self.assertEqual([(v.label, v.closed) for v in ch.closed], [("vehicle", True)])

    def test_is_night_window(self):
        self.assertTrue(events.is_night(local(2026, 1, 1, 23), ("19:00", "06:00")))
        self.assertTrue(events.is_night(local(2026, 1, 1, 3), ("19:00", "06:00")))
        self.assertFalse(events.is_night(local(2026, 1, 1, 12), ("19:00", "06:00")))
        self.assertTrue(events.is_night(local(2026, 1, 1, 12), ("10:00", "14:00")))


class Store(unittest.TestCase):
    def test_save_update_recover_fts(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "e.db")
            site = config.from_dict(site_dict())
            st = store.Store(path, site.relay)
            eb = events.EventBuilder(site)
            ch = walk(eb, "c1", 1, "person", DAY_T, 30)
            for v in ch.promoted:
                st.save(v)
            frame = next(v for v in ch.promoted if v.zone == "frame")
            row = st.get(frame.db_id)
            self.assertEqual(row["open"], 1)
            self.assertIn("http://relay:8080/rec/c1/index.m3u8?from=", row["clip"])
            frame.caption = "man in a red jacket"
            st.save(frame)
            if st.fts:
                hits = st.query("SELECT rowid FROM events_fts WHERE events_fts MATCH 'jacket'")
                self.assertEqual([r[0] for r in hits], [frame.db_id])
            st.close()
            st2 = store.Store(path)      # restart: rows left open are closed
            self.assertEqual(st2.get(frame.db_id)["open"], 0)
            st2.set_embedding(frame.db_id, "m", [3.0, 4.0])
            vec = st2.embeddings([frame.db_id], "m")[frame.db_id]
            self.assertAlmostEqual(vec[0], 0.6, places=5)
            self.assertEqual(st2.prune(1, now=DAY_T + 3 * 86400), 2)
            st2.close()


class Periods(unittest.TestCase):
    NOW = local(2026, 12, 3, 9, 30)   # a Thursday morning

    def p(self, text, now=None):
        return intent.parse_period(text, now or self.NOW)

    def test_calendar(self):
        self.assertEqual(self.p("today").t0, local(2026, 12, 3))
        y = self.p("yesterday")
        self.assertEqual((y.t0, y.t1), (local(2026, 12, 2), local(2026, 12, 3)))
        ln = self.p("last night")
        self.assertEqual((ln.t0, ln.t1), (local(2026, 12, 2, 19), local(2026, 12, 3, 6)))
        ln3 = self.p("last night", local(2026, 12, 3, 3))    # 3 am: tonight is still going, last night is before
        self.assertEqual((ln3.t0, ln3.t1), (local(2026, 12, 1, 19), local(2026, 12, 2, 6)))
        wd = time.localtime(self.NOW).tm_wday
        tw = self.p("this week compared to last week")
        self.assertEqual(tw.label, "this week")
        self.assertEqual(tw.t0, local(2026, 12, 3 - wd))
        self.assertEqual(tw.prev[0], local(2026, 12, 3 - wd - 7))
        lw = self.p("last week")
        self.assertEqual((lw.t0, lw.t1), (local(2026, 12, 3 - wd - 7), local(2026, 12, 3 - wd)))

    def test_relative_and_ranges(self):
        r = self.p("in the last 3 hours")
        self.assertEqual((r.t0, r.t1), (self.NOW - 3 * 3600, self.NOW))
        self.assertEqual(self.p("past hour").t0, self.NOW - 3600)
        b = self.p("between 10pm and 4am")    # later than now today: the most recent such range
        self.assertEqual((b.t0, b.t1), (local(2026, 12, 2, 22), local(2026, 12, 3, 4)))
        s = self.p("since 18:00")
        self.assertEqual(s.t0, local(2026, 12, 2, 18))
        d = self.p("what happened")
        self.assertFalse(d.explicit)
        self.assertEqual(d.t0, self.NOW - 86400)


class Intents(unittest.TestCase):
    def setUp(self):
        self.site = config.from_dict(site_dict())

    def test_tools_and_names(self):
        cases = {
            "how many vehicles in sector 4 this week compared to last?": ("compare", {"zones": ["sector-4"],
                                                                                      "labels": ["vehicle"]}),
            "anyone crawling near the fence last night?": ("list_events", {"zones": ["fence"], "flags": ["crawl",
                                                                                                         "night"]}),
            "how many trucks on camera 2 today": ("count", {"cameras": ["c2"], "raw_labels": ["truck"],
                                                            "labels": ["vehicle"]}),
            "busiest hours for elephants": ("busiest_hours", {"labels": ["wildlife"], "raw_labels": ["elephant"]}),
            "anything unusual today?": ("anomalies", {}),
            "find a white pickup": ("search", {"labels": ["vehicle"]}),
            "how many people crossed the wire": ("count", {"flags": ["crossed:wire"], "labels": ["person"]}),
            "camera status": ("status", {}),
        }
        for q, (tool, want) in cases.items():
            it = intent.parse(q, self.site)
            self.assertEqual(it.tool, tool, q)
            for k, v in want.items():
                self.assertEqual(it.args.get(k), v, f"{q}: {k}")


def populated(now: float) -> tuple[tools.Ctx, store.Store]:
    """A store with known visits around `now` (all in daylight on c1/c2)."""
    site = config.from_dict(site_dict())
    st = mk_store(":memory:", site.relay)
    eb = events.EventBuilder(site)
    tid = 0

    def put(cam, label, t, **kw):
        nonlocal tid
        tid += 1
        for v in walk(eb, cam, tid, label, t, 20, **kw).promoted:
            st.save(v)
        for v in eb.tick(t + 10).closed:
            st.save(v)
        return tid

    day = 86400
    for k in range(3):
        put("c2", "car", now - 3600 - k * 600)              # 3 cars today on c2 (frame only)
    for k in range(2):
        put("c2", "car", now - day - 3600 - k * 600)        # 2 the same hours yesterday
    put("c1", "person", now - 1800)                          # one person crossing sector-4
    fa = put("c2", "person", now - 1200)                     # a false alarm
    st.query("UPDATE events SET verified=0 WHERE track=?", (fa,))
    return tools.Ctx(site, st, now=lambda: now), st


def tearDownModule():
    for st in _STORES:
        st.close()


class Tools(unittest.TestCase):
    NOW = local(2026, 12, 3, 15, 0)

    def test_count_compare_busiest_list(self):
        ctx, _ = populated(self.NOW)
        r = tools.count(ctx, period="today", labels=["vehicle"])
        self.assertEqual(r["count"], 3)
        c = tools.compare(ctx, period="today", labels=["vehicle"])
        self.assertEqual((c["count"], c["previous_count"], c["delta"], c["pct"]), (3, 2, 1, 50))
        p = tools.count(ctx, period="today", labels=["person"])
        self.assertEqual((p["count"], p["false_alarms_excluded"]), (1, 1))
        z = tools.count(ctx, period="today", zones=["sector-4", "fence"])     # the person, counted once
        self.assertEqual(z["count"], 1)
        rz = tools.count(ctx, period="today", flags=["restricted"])          # lives on zone visits
        self.assertEqual(rz["count"], 1)
        b = tools.busiest_hours(ctx, period="today")
        self.assertEqual(b["hours"][0], {"hour": 13, "count": 2})
        ev = tools.list_events(ctx, period="today", alerts_only=True)
        self.assertEqual(ev["events"][0]["label"], "person")
        self.assertIn("rec/c1/index.m3u8", ev["events"][0]["clip"])
        self.assertIn("error", tools.call(ctx, "nope", {}))
        self.assertIn("up 50% from 2", answer.render(c, self.NOW))
        self.assertIn("within normal variation", answer.render(c, self.NOW))
        self.assertEqual(answer.short(c, self.NOW), "3 VEHI +50% vs 2 ns")

    def test_specs_are_json(self):
        ctx, _ = populated(self.NOW)
        s = tools.specs(ctx.site)
        json.dumps(s)
        self.assertEqual({x["function"]["name"] for x in s}, set(tools.TOOLS))


class Anomaly(unittest.TestCase):
    def test_rate_change(self):
        self.assertAlmostEqual(tools.rate_change_p(3, 2), 1.0)          # 5 events split 3/2: nothing
        self.assertAlmostEqual(tools.rate_change_p(10, 0), 2 * 0.5 ** 10)
        self.assertLess(tools.rate_change_p(140, 100), 0.05)
        self.assertGreater(tools.rate_change_p(27, 20), 0.05)
        self.assertEqual(tools.rate_change_p(0, 0), 1.0)

    def test_poisson(self):
        self.assertAlmostEqual(anomaly.poisson_sf(1, 1.0), 1 - math.exp(-1), places=12)
        self.assertAlmostEqual(anomaly.poisson_sf(3, 2.0), 1 - math.exp(-2) * (1 + 2 + 2), places=12)
        self.assertLess(anomaly.poisson_sf(30, 0.5), 1e-40)
        self.assertEqual(anomaly.poisson_sf(0, 3), 1.0)

    def test_needs_history(self):
        ctx, _ = populated(local(2026, 12, 3, 15))
        r = anomaly.anomalies(ctx, period="today")
        self.assertIn("note", r)
        self.assertIn("Not enough history", answer.render(r))


class Synthetic(unittest.TestCase):
    """The demo history, end to end through the service: the incidents must be found, numbers must match SQL."""

    @classmethod
    def setUpClass(cls):
        if config._toml is None:
            raise unittest.SkipTest("TOML needs Python 3.11+ or tomli")
        cls.site = config.load(EXAMPLE)
        cls.st = mk_store(":memory:", cls.site.relay)
        cls.now = local(2026, 12, 3, 9, 30)
        cls.gen = synth.generate(cls.site, cls.st, days=28, now=cls.now)
        cls.ctx = tools.Ctx(cls.site, cls.st, now=lambda: cls.now)

    def ask(self, q):
        return llm.ask(self.ctx, q)

    def test_incidents(self):
        r = self.ask("anyone crawling near the fence last night?")
        self.assertEqual(r["results"][0]["total"], 1)
        self.assertIn("crawling under the fence", r["answer"])
        r = self.ask("find a white pickup")
        self.assertIn("white pickup", r["results"][0]["events"][0]["caption"])
        r = self.ask("anything unusual last night?")
        kinds = {(a["kind"], a["cam"], a["label"]) for a in r["results"][0]["anomalies"]}
        self.assertIn(("rate", "c1", "vehicle"), kinds)
        self.assertIn(("new", "c2", "person"), kinds)
        r = self.ask("how many people at the waterhole in the last 6 hours")
        self.assertEqual(r["results"][0]["false_alarms_excluded"], 1)

    def test_numbers_are_sql(self):
        r = self.ask("how many vehicles in sector 4 this week compared to last week?")["results"][0]
        per = intent.parse_period("this week", self.now)
        n = self.st.query("SELECT COUNT(*) FROM events WHERE zone='sector-4' AND label='vehicle' AND t_start>=? "
                          "AND t_start<? AND (verified IS NULL OR verified=1)", (per.t0, per.t1))[0][0]
        m = self.st.query("SELECT COUNT(*) FROM events WHERE zone='sector-4' AND label='vehicle' AND t_start>=? "
                          "AND t_start<? AND (verified IS NULL OR verified=1)", per.prev)[0][0]
        self.assertEqual((r["count"], r["previous_count"]), (n, m))
        self.assertGreater(self.gen["events"], 3000)

    def test_radio_budget_held(self):
        self.assertLessEqual(self.gen["radio_airtime_s"], 28 * 24 * 36)


class LLM(unittest.TestCase):
    NOW = local(2026, 12, 3, 15, 0)

    def test_tool_call_then_grounded_answer(self):
        def chat(body):
            if not any(m["role"] == "tool" for m in body["messages"]):
                return {"role": "assistant", "content": "", "tool_calls": [{"id": "1", "type": "function", "function": {
                    "name": "compare", "arguments": json.dumps({"period": "today", "labels": ["vehicle"]})}}]}
            res = json.loads(next(m for m in body["messages"] if m["role"] == "tool")["content"])
            return {"role": "assistant",
                    "content": f"<think>count</think>{res['count']} vehicles today, up {res['pct']}%."}
        ai = FakeAI(chat)
        try:
            ctx, _ = populated(self.NOW)
            r = llm.ask(ctx, "vehicles today vs yesterday?", llm.Client(ai.url, "m"))
            self.assertEqual(r["source"], "llm")
            self.assertEqual(r["answer"], "3 vehicles today, up 50%.")
            self.assertIn("tools", ai.requests[0][1])
        finally:
            ai.close()

    def test_invented_number_is_rejected(self):
        def chat(body):
            if not any(m["role"] == "tool" for m in body["messages"]):
                return {"role": "assistant", "content": "", "tool_calls": [{"id": "1", "type": "function", "function": {
                    "name": "count", "arguments": "{\"labels\": [\"vehicle\"], \"period\": \"today\"}"}}]}
            return {"role": "assistant", "content": "About 42 vehicles today."}
        ai = FakeAI(chat)
        try:
            ctx, _ = populated(self.NOW)
            r = llm.ask(ctx, "how many vehicles today", llm.Client(ai.url, "m"))
            self.assertEqual(r["ungrounded"], ["42"])
            self.assertTrue(r["answer"].startswith("3 vehicles"))
        finally:
            ai.close()

    def test_model_down_falls_back(self):
        ctx, _ = populated(self.NOW)
        r = llm.ask(ctx, "how many vehicles today", llm.Client("http://127.0.0.1:9/v1", "m", timeout=1))
        self.assertEqual(r["source"], "rules")
        self.assertIn("llm_error", r)

    def test_embeddings_search(self):
        ai = FakeAI()
        try:
            ctx, st = populated(self.NOW)
            emb = llm.Client(ai.url, "e")
            rows = st.query("SELECT id, text FROM events")
            for r, v in zip(rows, emb.embed([r["text"] for r in rows]), strict=True):
                st.set_embedding(r["id"], "e", v)
            ctx.embedder = emb
            r = semantic.search(ctx, "person crossed wire restricted")
            self.assertIn("embeddings", r["backend"])
            self.assertEqual(r["events"][0]["label"], "person")
        finally:
            ai.close()

    def test_grounding_numbers(self):
        res = [{"count": 12, "pct": 35, "t_start": local(2026, 12, 3, 21, 14)}]
        self.assertEqual(llm.ungrounded("12 sightings, up 35% at 21:14", res), [])
        self.assertEqual(llm.ungrounded("13 sightings", res), ["13"])


class Verify(unittest.TestCase):
    def test_parse(self):
        v = verify.parse_verdict('<think>a box...</think><answer>{"confirmed": true, "what": "person", '
                                 '"caption": "man, red jacket", "threat": "low"}</answer>')
        self.assertEqual((v.confirmed, v.what, v.caption, v.threat), (True, "person", "man, red jacket", "low"))
        self.assertFalse(verify.parse_verdict('{"confirmed": "no"}').confirmed)
        self.assertTrue(verify.parse_verdict('confirmed: true, it is a person').confirmed)
        self.assertIsNone(verify.parse_verdict("I cannot tell").confirmed)

    def test_split_jpegs(self):
        a, b = b"\xff\xd8abc\xff\xd9", b"\xff\xd8de\xff\xd9"
        self.assertEqual(verify.split_jpegs(a + b + b"\xff\xd8tail"), [a, b])

    def test_judge_sends_frames(self):
        ai = FakeAI(lambda body: {"role": "assistant", "content": '{"confirmed": false, "what": "stump"}'})
        try:
            site = config.from_dict(site_dict())
            v = walk(events.EventBuilder(site), "c1", 1, "person", DAY_T, 20).promoted[0]
            vd = verify.judge(llm.Client(ai.url, "vlm"), [b"\xff\xd8x\xff\xd9"] * 4, v, ["restricted"])
            self.assertFalse(vd.confirmed)
            self.assertEqual(images_in(ai.requests[0][1]), 4)
        finally:
            ai.close()


class Cascade(unittest.TestCase):
    """Service alert routing with a scripted verifier."""

    def run_case(self, verdict: bool | None, crawl: bool, wait_s: float = 3.0):
        site = config.from_dict(site_dict())
        site.models = {"vlm": {"url": "x", "model": "m", "timeout_s": 2}}
        content = "{}" if verdict is None else json.dumps({"confirmed": verdict, "caption": "seen"})
        ai = FakeAI(lambda body: {"role": "assistant", "content": content})
        clock = [DAY_T]
        radio = lora.Radio({"transport": "null"}, clock=lambda: clock[0])
        st = mk_store(":memory:")
        svc = service.Service(site, st, radio=radio, clock=lambda: clock[0], vlm=llm.Client(ai.url, "m"),
                              grab=lambda job: [b"\xff\xd8j\xff\xd9"])
        try:
            # crawl: a prone box on c2 (no zones), severity 3; else: standing in restricted sector-4, severity 2
            cam, box = ("c2", [0.6, 0.74, 0.8, 0.8]) if crawl else ("c1", [0.6, 0.6, 0.65, 0.75])
            for i in range(20):
                svc.handle(cam, {"w": 1000, "h": 1000, "objects": [obj(1, "person", box)]}, DAY_T + i * 0.1)
            t_end = time.time() + 5
            clock[0] = DAY_T + 4
            while time.time() < t_end:
                svc.step(clock[0])
                if svc.verifier.done and not svc.held:
                    break
                time.sleep(0.02)
            clock[0] += wait_s
            svc.step(clock[0])
            return [s[1] for s in radio.sent], st, svc
        finally:
            svc.stop()
            ai.close()

    def test_confirmed_low_severity_sent_verified(self):
        sent, st, _ = self.run_case(True, crawl=False)
        self.assertEqual(len(sent), 1)
        self.assertTrue(sent[0].endswith("|V"), sent)
        self.assertEqual({r["verified"] for r in st.query("SELECT verified FROM events")}, {1})
        self.assertEqual(st.query("SELECT caption FROM events LIMIT 1")[0][0], "seen")

    def test_rejected_low_severity_never_sent(self):
        sent, st, svc = self.run_case(False, crawl=False)
        self.assertEqual(sent, [])
        self.assertEqual(svc.stats["false_alarms"], 1)

    def test_high_severity_sent_then_retracted(self):
        sent, _, _ = self.run_case(False, crawl=True)
        self.assertTrue(sent[0].startswith("!3") and sent[0].endswith("|?"), sent)
        self.assertEqual(lora.decode_alert(sent[-1])["retract"], lora.decode_alert(sent[0])["seq"])

    def test_undecided_sent_unverified(self):
        sent, _, _ = self.run_case(None, crawl=False)
        self.assertEqual(len(sent), 1)
        self.assertTrue(sent[0].endswith("|?"))


class Vectors(unittest.TestCase):
    """The in-memory vector index, the embedding worker (retries, sweep) and image embeddings."""

    def test_index_numpy_and_pure_python_agree(self):
        import random
        rng = random.Random(7)
        vecs = {i: [rng.gauss(0, 1) for _ in range(24)] for i in range(1, 301)}
        q = [rng.gauss(0, 1) for _ in range(24)]
        cand = list(range(1, 301, 3))
        results = []
        saved = store.np
        try:
            for np_mod in ([saved] if saved is not None else []) + [None]:
                store.np = np_mod
                st = mk_store(":memory:")
                for i in vecs:
                    st.db.execute("INSERT INTO events (id, cam, track, label, raw_label, zone, t_start, t_end, dur, "
                                  "max_score, n, flags, reasons, tags, severity, text) VALUES "
                                  "(?, 'c1', ?, 'person', 'person', 'frame', 0, 1, 1, 0.9, 1, ' ', ' ', ' ', 0, 'x')",
                                  (i, i))
                for i, v in list(vecs.items())[:150]:
                    st.set_embedding(i, "m", v)
                st.index("m")                       # loaded from the table, then kept current on write
                for i, v in list(vecs.items())[150:]:
                    st.set_embedding(i, "m", v)
                st.set_embedding(4, "m", q)         # replaced: now the best match
                results.append(st.nearest("m", q, cand, 5))
                self.assertEqual(results[-1][0][0], 4)
                self.assertAlmostEqual(results[-1][0][1], 1.0, places=2)
                self.assertTrue(all(i in cand for i, _ in st.nearest("m", q, cand, 50)))
                self.assertEqual(len(st.nearest("m", q, None, 1000)), 300)
        finally:
            store.np = saved
        if len(results) == 2:
            self.assertEqual([i for i, _ in results[0]], [i for i, _ in results[1]])
            for (_, a), (_, b) in zip(results[0], results[1], strict=True):
                self.assertAlmostEqual(a, b, places=2)     # float16 rows vs float32

    def test_stale_and_migration(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "wg.db")
            st = store.Store(path)
            st.db.execute("DROP TABLE embeddings")
            st.db.execute("CREATE TABLE embeddings (id INTEGER PRIMARY KEY, model TEXT, vec BLOB)")  # first layout
            st.close()
            st = mk_store(path)
            self.assertIn("crc", [r[1] for r in st.db.execute("PRAGMA table_info(embeddings)")])
            eb = events.EventBuilder(config.from_dict(site_dict()))
            for v in walk(eb, "c2", 1, "car", DAY_T, 20).promoted:
                st.save(v)
            vs = eb.tick(DAY_T + 10).closed
            for v in vs:
                st.save(v)
            frame = vs[0]
            self.assertEqual([r["id"] for r in st.stale_embeddings("m")], [frame.db_id])
            st.set_embedding(frame.db_id, "m", [1.0, 0.0], frame.text())
            self.assertEqual(st.stale_embeddings("m"), [])
            frame.caption = "white pickup"           # the text changed: stale again
            st.save(frame)
            self.assertEqual([r["id"] for r in st.stale_embeddings("m")], [frame.db_id])
            self.assertEqual(st.stale_embeddings("m", skip={frame.db_id}), [])
            self.assertEqual(len(st.index("m")), 1)
            st.prune(1, now=DAY_T + 3 * 86400)
            self.assertEqual(len(st.index("m")), 0)  # pruned with its event

    def _service(self, ai, **kw):
        site = config.from_dict(site_dict())
        site.models = {"embed": {"url": ai.url, "model": "e", "backfill_idle_s": 1, "retry_s": 0.1}}
        st = mk_store(":memory:")
        emb = llm.Client.from_cfg(site.models["embed"])
        svc = service.Service(site, st, radio=lora.Radio({"transport": "null"}), embedder=emb, **kw)
        self.addCleanup(svc.stop)
        return svc, st

    def _wait(self, cond, s=15.0):
        t_end = time.time() + s
        while time.time() < t_end and not cond():
            time.sleep(0.05)
        return cond()

    def test_embedder_retries_then_sweeps_and_skips_refused(self):
        down = [3]

        def embed_fn(body):
            if down[0] > 0:
                down[0] -= 1
                return 503                               # model still loading
            if any("poison" in t for t in body["input"]):
                return 400                               # this text is refused, whatever the batch
            return None
        ai = FakeAI(embed_fn=embed_fn)
        self.addCleanup(ai.close)
        svc, st = self._service(ai)
        svc.halt.set()                                   # park the worker while the store fills
        svc.workers[0].join(5)
        for tid in range(1, 5):                          # four cars, visits closed (frame zone only on c2)
            for i in range(20):
                svc.handle("c2", {"w": 1000, "h": 1000, "objects": [obj(tid, "car", [0.1 + i * 0.02, 0.6,
                                                                                    0.2 + i * 0.02, 0.7])]},
                           DAY_T + tid * 100 + i * 0.1)
        svc.step(DAY_T + 1000)
        st.query("UPDATE events SET text = text || ', poison' WHERE track = 2")
        rows = st.query("SELECT id FROM events")
        self.assertEqual(len(rows), 4)
        svc.halt.clear()                                 # restart the worker: queue (4 jobs) + sweep
        svc.workers = []
        svc._spawn(svc._embed_worker, "embedder")
        ok = self._wait(lambda: svc.embed_stats["done"] >= 3 and svc.embed_stats["refused"] >= 1)
        self.assertTrue(ok, svc.embed_stats)
        self.assertGreaterEqual(svc.embed_stats["errors"], 3)
        have = {r["id"] for r in st.query("SELECT id FROM embeddings WHERE model='e'")}
        poison = st.query("SELECT id FROM events WHERE track = 2")[0]["id"]
        self.assertEqual(have, {r["id"] for r in rows})  # the refused one keeps the vector of its earlier text
        self.assertEqual(svc.embed_skip, {poison})
        # a caption arriving with nobody enqueuing it: the idle sweep re-embeds the changed text
        target = min(have - {poison})
        st.query("UPDATE events SET text = text || ', white pickup' WHERE id = ?", (target,))
        self.assertTrue(self._wait(lambda: not st.stale_embeddings("e", skip=svc.embed_skip)))
        self.assertEqual(st.stale_embeddings("e"), [st.query("SELECT id, text FROM events WHERE id=?",
                                                              (poison,))[0]])

    def test_image_embeddings_find_uncaptioned_objects(self):
        ai = FakeAI(dim=64)
        self.addCleanup(ai.close)
        shows = {1: b"white pickup truck", 2: b"brown dog", 3: b"person in a green jacket"}
        crops = []

        def crop(cam, box):
            crops.append((cam, box))
            return b"\xff\xd8 " + shows[len(crops)] + b" \xff\xd9"
        site = config.from_dict(site_dict())
        site.models = {"clip": {"url": ai.url, "model": "clip"}}
        st = mk_store(":memory:")
        svc = service.Service(site, st, radio=lora.Radio({"transport": "null"}),
                              clip=llm.Client.from_cfg(site.models["clip"]), crop=crop)
        self.addCleanup(svc.stop)
        for tid, label in ((1, "car"), (2, "dog"), (3, "person")):
            for i in range(20):
                svc.handle("c1", {"w": 1000, "h": 1000, "objects": [obj(tid, label, [0.1 + i * 0.01, 0.55,
                                                                                   0.15 + i * 0.01, 0.7])]},
                           DAY_T + tid * 100 + i * 0.1)
        svc.step(DAY_T + 1000)
        self.assertTrue(self._wait(lambda: svc.clip_stats["done"] == 3), svc.clip_stats)
        self.assertEqual(len(crops), 3)                  # one crop per object, not per zone visit
        reqs = [b for path, b in ai.requests if path.endswith("/embeddings")]
        self.assertTrue(reqs[0]["input"][0].startswith("data:image/jpeg;base64,"))
        self.assertNotIn("input_type", reqs[0])
        ctx = svc.ctx
        ctx.now = lambda: DAY_T + 1000
        for q, label in (("find a white pickup", "vehicle"), ("anyone in a green jacket", "person")):
            r = semantic.search(ctx, q)
            self.assertIn("images", r["backend"], r)
            self.assertEqual(r["events"][0]["label"], label, (q, r["events"]))
        # filtered to a zone: the zone visit maps to its object's crop
        r = semantic.search(ctx, "white pickup", zones=["sector-4"])
        self.assertEqual(r["events"][0]["label"], "vehicle", r)
        self.assertEqual(svc.live()["clip"]["done"], 3)

    def test_crop_covers_recent_path(self):
        eb = events.EventBuilder(config.from_dict(site_dict()))
        walk(eb, "c2", 1, "car", DAY_T, 50, x0=0.1, dx=0.01, w=0.1)   # 5 s moving right 0.1 per second
        v = eb.visits[("c2", 1, "frame")]
        self.assertAlmostEqual(v.box[0], 0.59)
        x0, _, x1, _ = v.span(3.0)
        self.assertAlmostEqual(x0, 0.29, places=2)   # where it was 3 s ago
        self.assertAlmostEqual(x1, 0.69, places=2)
        self.assertEqual(v.span(0), v.box)

    def test_search_survives_model_down(self):
        ctx, st = populated(local(2026, 12, 3, 9, 30))
        st.set_embedding(st.query("SELECT id FROM events LIMIT 1")[0]["id"], "e", [1.0, 0.0])
        ctx.embedder = llm.Client("http://127.0.0.1:9/v1", "e", timeout=1)
        r = semantic.search(ctx, "person crossed wire")
        self.assertTrue(r["events"])
        self.assertIn("errors", r)


class LoRa(unittest.TestCase):
    def test_airtime_semtech(self):
        self.assertAlmostEqual(lora.airtime_s(20, 7) * 1000, 56.576, places=3)
        self.assertAlmostEqual(lora.airtime_s(20, 12) * 1000, 1318.912, places=3)   # LDRO on at SF12/125k
        self.assertGreater(lora.airtime_s(21, 7), lora.airtime_s(20, 7) - 1e-12)

    def test_duty_cycle(self):
        d = lora.DutyCycle(0.01, 3600)
        t = 1000.0
        for _ in range(36):
            self.assertTrue(d.can_send(1.0, t))
            d.record(1.0, t)
        self.assertFalse(d.can_send(1.0, t))
        self.assertAlmostEqual(d.wait_s(1.0, t + 10), 3590)
        self.assertTrue(d.can_send(1.0, t + 3600))

    def test_codec(self):
        site = config.from_dict(site_dict())
        v = walk(events.EventBuilder(site), "c1", 1, "person", DAY_T, 30).promoted[0]
        s = lora.encode_alert(v, ["restricted", "line:wire"], 0x1A7, "V")
        d = lora.decode_alert(s)
        self.assertEqual((d["severity"], d["seq"], d["cls"], d["reasons"], d["verdict"]),
                         (3, 0xA7, "PER", ["wire", "zone"], "V"))
        for text in (s, "x" * 300):
            self.assertEqual(lora.unpack(lora.pack(text, True), True), text)
        self.assertLess(len(lora.pack(s, True)), len(s))

    def test_fragments(self):
        data = bytes(range(256)) * 2
        frags = lora.fragment(data, 51, 7)
        self.assertTrue(all(len(f) <= 51 for f in frags))
        r = lora.Reassembler()
        out = None
        for f in reversed(frags):
            out = r.add(f, 0.0) or out
        self.assertEqual(out, data)

    def test_radio_priority_and_expiry(self):
        clock = [0.0]
        radio = lora.Radio({"transport": "null", "duty_cycle": 0.01, "window_s": 5, "sf": 7, "max_age_s": 60},
                           clock=lambda: clock[0])   # 50 ms per 5 s: one short message
        radio.enqueue("low", 1)
        radio.enqueue("high", 3)
        radio.pump()
        self.assertEqual([s[1] for s in radio.sent], ["high"])
        clock[0] = 100        # 'low' is now stale
        radio.pump()
        self.assertEqual(radio.stats["expired"], 1)

    def test_gate_merge_and_cooldown(self):
        site = config.from_dict(site_dict())
        radio = lora.Radio({"transport": "null"})
        gate = lora.AlertGate(radio, cooldown_s=120, merge_s=1.0)
        ch = walk(events.EventBuilder(site), "c1", 1, "person", DAY_T, 30)
        for a in ch.alerts:
            gate.add(a)
        self.assertEqual(gate.ready(DAY_T + 0.5), [])
        (k, v, rs), = gate.ready(DAY_T + 5)
        self.assertEqual((v.zone, rs), ("sector-4", ["line:wire", "restricted"]))
        self.assertIsNotNone(gate.send(k, v, rs, "?", DAY_T + 5))
        self.assertIsNone(gate.send(k, v, ["restricted"], "?", DAY_T + 30))     # same place, cooling down
        self.assertIsNotNone(gate.send(k, v, ["restricted"], "?", DAY_T + 200))


if __name__ == "__main__":
    unittest.main()
