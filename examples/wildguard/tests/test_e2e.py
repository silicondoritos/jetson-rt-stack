"""End to end with the real jrt_toolkit binaries (skipped when they are not built).

  pipeline:  jrt-synth --dets -> jrt-track -> wildguard service (events, rules, store, radio)
  verified:  + jrt-synth video -> x264 -> jrt-push -> jrt-relay (token) ; on an alert the verifier pulls
             4 frames from the relay's LL-HLS live edge with ffmpeg and asks a (stand-in) VLM; every new
             object's crop is pulled the same way and embedded by a (stand-in) image model

JRT_BIN overrides where the binaries are (default ../jrt_toolkit/build).
"""
from __future__ import annotations

import json
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import unittest
import urllib.request

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(__file__))

from fakeai import FakeAI, images_in  # noqa: E402

from wildguard import config, llm, lora, semantic, service, store, tools  # noqa: E402

TK = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "jrt_toolkit"))
BIN = os.environ.get("JRT_BIN", os.path.join(TK, "build"))
NEEDED = ("jrt-synth", "jrt-track", "jrt-relay", "jrt-push")
HAVE_BIN = all(os.access(os.path.join(BIN, b), os.X_OK) for b in NEEDED)


def free_port(kind=socket.SOCK_DGRAM) -> int:
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def has_x264() -> bool:
    if not shutil.which("ffmpeg"):
        return False
    out = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
    return "libx264" in out


def site_for(obj_port: int, relay: str = "", token: str = "") -> config.Site:
    return config.from_dict({
        "site": {"name": "e2e", "relay": relay, "relay_token": token},
        "rules": {"alert_cooldown_s": 1},
        "camera": [{"name": "cam1", "objects": f"udp://127.0.0.1:{obj_port}",
                    "zone": [{"name": "yard", "polygon": [[0, 0.5], [1, 0.5], [1, 1], [0, 1]], "restricted": True}],
                    "line": [{"name": "mid", "points": [[0.5, 0], [0.5, 1]]}]}],
    })


@unittest.skipUnless(HAVE_BIN, f"jrt_toolkit binaries not built in {BIN}")
class Pipeline(unittest.TestCase):
    def setUp(self):
        self.procs: list[subprocess.Popen] = []
        self.stop = threading.Event()

    def tearDown(self):
        self.stop.set()
        for p in reversed(self.procs):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(3)
                except subprocess.TimeoutExpired:
                    p.kill()
        for p in self.procs:
            for f in (p.stdout, p.stderr):
                if f:
                    f.close()

    def spawn(self, *args, **kw) -> subprocess.Popen:
        kw.setdefault("stderr", subprocess.DEVNULL)
        kw.setdefault("stdout", subprocess.DEVNULL)
        p = subprocess.Popen([str(a) for a in args], **kw)
        self.procs.append(p)
        return p

    def start_service(self, site, **kw) -> tuple[service.Service, store.Store]:
        st = store.Store(":memory:", site.relay)
        self.addCleanup(st.close)
        svc = service.Service(site, st, radio=lora.Radio({"transport": "null"}), **kw)
        th = threading.Thread(target=service.run, args=(svc, self.stop), daemon=True)
        th.start()
        self.addCleanup(th.join, 5)
        time.sleep(0.2)
        return svc, st

    def test_detections_to_events(self):
        det, objs = free_port(), free_port()
        svc, st = self.start_service(site_for(objs))
        self.spawn(f"{BIN}/jrt-track", "--in", f"udp://127.0.0.1:{det}", "--out", f"udp://127.0.0.1:{objs}",
                   "--labels", f"{TK}/data/coco80.txt")
        time.sleep(0.3)
        synth = self.spawn(f"{BIN}/jrt-synth", "--size", "960x540", "--fps", "30", "--secs", "6", "--dets",
                           f"udp://127.0.0.1:{det}")
        synth.wait(20)
        time.sleep(2.5)            # visits close 2 s after their object was last seen
        svc.step()
        self.stop.set()
        time.sleep(0.3)

        self.assertGreater(svc.stats["datagrams"], 120)
        self.assertEqual(svc.stats["bad"], 0)
        ctx = tools.Ctx(svc.site, st)
        by = tools.count(ctx, period="last hour")["by_label"]
        for cls in ("person", "vehicle", "wildlife"):   # jrt-synth: a person, a car and a dog
            self.assertGreaterEqual(by.get(cls, 0), 1, by)
        reasons = " ".join(r["reasons"] for r in st.query("SELECT reasons FROM events"))
        self.assertIn("restricted", reasons)
        self.assertIn("line:mid", reasons)
        self.assertGreaterEqual(svc.radio.stats["sent"], 1)
        rows = st.query("SELECT COUNT(*) FROM events WHERE open=1")
        self.assertEqual(rows[0][0], 0)

    @unittest.skipUnless(has_x264(), "ffmpeg with libx264 not found")
    def test_alert_verified_on_live_frames(self):
        ing, sub, http = free_port(socket.SOCK_STREAM), free_port(socket.SOCK_STREAM), free_port(socket.SOCK_STREAM)
        rtp, det, objs = free_port(), free_port(), free_port()
        tok = "e2e-secret"
        relay = f"http://127.0.0.1:{http}"
        self.spawn(f"{BIN}/jrt-relay", "--ingest", f"127.0.0.1:{ing}", "--sub", f"127.0.0.1:{sub}", "--http",
                   f"127.0.0.1:{http}", "--web", f"{TK}/web", "--token", tok, "--part-ms", "200")
        for _ in range(50):
            try:
                urllib.request.urlopen(f"{relay}/time", timeout=0.5).read()
                break
            except OSError:
                time.sleep(0.1)
        self.spawn(f"{BIN}/jrt-push", "--in", f"rtp://127.0.0.1:{rtp}", "--relay", f"127.0.0.1:{ing}", "--token",
                   tok, "--stream", "cam1")
        self.spawn(f"{BIN}/jrt-track", "--in", f"udp://127.0.0.1:{det}", "--out", f"udp://127.0.0.1:{objs}",
                   "--labels", f"{TK}/data/coco80.txt")
        synth = self.spawn(f"{BIN}/jrt-synth", "--size", "960x540", "--fps", "30", "--secs", "25", "--dets",
                           f"udp://127.0.0.1:{det}", stdout=subprocess.PIPE)
        self.spawn("ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s",
                   "960x540", "-r", "30", "-i", "-", "-c:v", "libx264", "-preset", "ultrafast", "-tune",
                   "zerolatency", "-g", "15", "-bf", "0", "-b:v", "2M", "-x264-params", "repeat-headers=1", "-f",
                   "rtp", "-pkt_size", "1200", "-sdp_file", "/dev/null", f"rtp://127.0.0.1:{rtp}",
                   stdin=synth.stdout)
        # wait until the live playlist exists, then start watching objects
        for _ in range(100):
            try:
                urllib.request.urlopen(f"{relay}/live/cam1/index.m3u8?t={tok}", timeout=1).read()
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.fail("relay never published cam1")

        def chat(body):
            n = images_in(body)
            return {"role": "assistant", "content": "<think>looking</think>" + json.dumps(
                {"confirmed": True, "what": "box", "caption": f"grey test pattern block, {n} frames", "threat": "low"})}
        ai = FakeAI(chat)
        self.addCleanup(ai.close)
        site = site_for(objs, relay, tok)
        site.models = {"vlm": {"url": ai.url, "model": "vlm", "timeout_s": 15, "frames": 4, "fps": 4},
                       "clip": {"url": ai.url, "model": "clip"}}
        svc, st = self.start_service(site, vlm=llm.Client(ai.url, "vlm"),
                                     clip=llm.Client.from_cfg(site.models["clip"]))

        deadline = time.time() + 20
        while time.time() < deadline and not st.query("SELECT 1 FROM events WHERE verified=1"):
            time.sleep(0.2)
        self.assertTrue(ai.requests, "the verifier never called the VLM")
        jpegs = [c for path, b in ai.requests if path.endswith("/chat/completions")
                 for m in b["messages"] if isinstance(m["content"], list)
                 for c in m["content"] if c["type"] == "image_url"]
        self.assertGreaterEqual(len(jpegs), 4)
        self.assertTrue(all(c["image_url"]["url"].startswith("data:image/jpeg;base64,/9j/") for c in jpegs))
        row = st.query("SELECT caption, text FROM events WHERE verified=1 LIMIT 1")
        self.assertTrue(row, "no event was marked verified")
        self.assertIn("4 frames", row[0]["caption"])
        hits = semantic.search(tools.Ctx(site, st), "grey pattern block", period="last hour")
        self.assertTrue(hits["events"] and hits["events"][0]["verified"] == 1)
        self.assertGreaterEqual(svc.verifier.confirmed, 1)
        # image embeddings: one crop per object, cut from the live stream, sent as a JPEG data URL
        deadline = time.time() + 15
        while time.time() < deadline and svc.clip_stats["done"] < 3:
            time.sleep(0.2)
        crops = [b["input"][0] for path, b in ai.requests if path.endswith("/embeddings")]
        self.assertGreaterEqual(len(crops), 3, svc.clip_stats)      # jrt-synth: a person, a car, a dog
        self.assertTrue(all(c.startswith("data:image/jpeg;base64,/9j/") for c in crops))
        if os.environ.get("WG_DUMP"):   # look at what the image model was shown
            import base64
            for i, c in enumerate(crops):
                with open(os.path.join(os.environ["WG_DUMP"], f"crop{i}.jpg"), "wb") as f:
                    f.write(base64.b64decode(c.split(",", 1)[1]))
        n_img = st.query("SELECT COUNT(*) FROM embeddings e JOIN events v ON v.id = e.id "
                         "WHERE e.model = 'clip' AND v.zone = 'frame'")[0][0]
        self.assertGreaterEqual(n_img, 3)
        live = svc.live()
        print(f"\n  verifier: {svc.verifier.done} verdicts, frame grab p50 {live['verify_grab_ms_p50']} ms "
              f"(4 frames from the LL-HLS live edge), stand-in model p50 {live['verify_judge_ms_p50']} ms"
              f"\n  image vectors: {live['clip']['done']} objects, crop grab p50 {live['clip']['grab_ms_p50']} ms",
              file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
