"""Alert verification with a vision-language model: the GPU works only when something happened.

The always-on path is cheap (detector + tracker on the accelerator, rules in
this process). When a rule fires, a second opinion is asked of a VLM on a
one-second clip from the live stream: four frames at 4 fps with the tracked
object boxed in red. It answers in JSON: is the detection real, what is it,
a one-line caption (colour, posture, what it carries), a threat level. The
verdict gates the radio (false alarms do not cost airtime) and the caption
becomes searchable text ("white pickup") the detector could never produce.

Any OpenAI-compatible vision endpoint works. On a Jetson AGX Orin / Thor the
natural choice is NVIDIA Cosmos-Reason2 (a reasoning VLM for physical-world
video, served as a NIM or by vLLM; NVIDIA's VSS blueprint uses it the same
way, to review alerts from a CV pipeline); smaller VLMs fit an Orin NX.
"""
from __future__ import annotations

import base64
import json
import queue
import re
import subprocess
import threading
import time
from dataclasses import dataclass, field
from typing import Callable

from . import llm
from .events import Visit

PROMPT = """You check alerts from an outdoor security camera on a nature reserve.
The {n} frames are {dt:.2f} s apart; the red box marks the tracked object.
The detector says: {what}. Alert: {reasons}.
Is there really a {label} in the red box?
Reply with JSON only:
{{"confirmed": true or false, "what": "<object in the box, 1-3 words>",
"caption": "<one sentence: appearance, colour, posture, what it carries or does>",
"threat": "none" or "low" or "high"}}"""


@dataclass
class Verdict:
    confirmed: bool | None          # None: could not decide (no frames, model error, unparseable)
    what: str = ""
    caption: str = ""
    threat: str = ""
    error: str = ""
    raw: str = ""
    grab_ms: float = 0.0     # pulling frames from the live stream
    judge_ms: float = 0.0    # the model


@dataclass
class Job:
    visit: Visit
    reasons: list[str]
    t: float
    frames: list[bytes] = field(default_factory=list)


def grab_frames(relay: str, cam: str, box: list[float] | None, n: int = 4, fps: float = 4.0, token: str = "",
                ffmpeg: str = "ffmpeg", timeout: float = 15.0) -> list[bytes]:
    """n JPEG frames from the live edge of the camera's LL-HLS stream, the box drawn in."""
    vf = [f"fps={fps}"]
    if box and len(box) == 4:
        x0, y0, x1, y1 = (min(1.0, max(0.0, float(v))) for v in box)
        vf.append(f"drawbox=x=iw*{x0:.4f}:y=ih*{y0:.4f}:w=iw*{x1 - x0:.4f}:h=ih*{y1 - y0:.4f}:color=red@0.9:t=4")
    vf.append("scale=-2:'min(ih,720)'")
    cmd = [ffmpeg, "-nostdin", "-loglevel", "error"]
    if token:
        cmd += ["-headers", f"Cookie: jrt_t={token}\r\n"]
    cmd += ["-live_start_index", "-1", "-i", f"{relay}/live/{cam}/index.m3u8", "-vf", ",".join(vf),
            "-frames:v", str(n), "-f", "image2pipe", "-c:v", "mjpeg", "-q:v", "4", "-"]
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return []
    return split_jpegs(p.stdout)


def grab_crop(relay: str, cam: str, box: list[float], margin: float = 0.15, side: int = 448, token: str = "",
              ffmpeg: str = "ffmpeg", timeout: float = 15.0) -> bytes | None:
    """One JPEG of the object: the box (normalized x0 y0 x1 y1) plus a margin, from the live edge, longest side
    at most `side` px. For image embeddings (CLIP-style models want the object, not the whole scene)."""
    x0, y0, x1, y1 = (float(v) for v in box)
    mx, my = (x1 - x0) * margin, (y1 - y0) * margin
    x0, y0 = max(0.0, x0 - mx), max(0.0, y0 - my)
    x1, y1 = min(1.0, x1 + mx), min(1.0, y1 + my)
    if x1 - x0 < 0.005 or y1 - y0 < 0.005:
        return None
    vf = (f"crop=w=iw*{x1 - x0:.4f}:h=ih*{y1 - y0:.4f}:x=iw*{x0:.4f}:y=ih*{y0:.4f},"
          f"scale=w='min(iw,{side})':h='min(ih,{side})':force_original_aspect_ratio=decrease")
    cmd = [ffmpeg, "-nostdin", "-loglevel", "error"]
    if token:
        cmd += ["-headers", f"Cookie: jrt_t={token}\r\n"]
    cmd += ["-live_start_index", "-1", "-i", f"{relay}/live/{cam}/index.m3u8", "-vf", vf,
            "-frames:v", "1", "-f", "image2pipe", "-c:v", "mjpeg", "-q:v", "3", "-"]
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return None
    jpegs = split_jpegs(p.stdout)
    return jpegs[0] if jpegs else None


def data_url(jpeg: bytes) -> str:
    return "data:image/jpeg;base64," + base64.b64encode(jpeg).decode()


def split_jpegs(data: bytes) -> list[bytes]:
    out, i = [], 0
    while True:
        a = data.find(b"\xff\xd8", i)
        if a < 0:
            break
        b = data.find(b"\xff\xd9", a + 2)
        if b < 0:
            break
        out.append(data[a:b + 2])
        i = b + 2
    return out


def parse_verdict(text: str) -> Verdict:
    t = llm.THINK.sub("", text or "")
    t = re.sub(r"</?answer>", "", t)
    m = re.search(r"\{.*\}", t, re.S)
    if m:
        try:
            d = json.loads(m.group(0))
            c = d.get("confirmed")
            if isinstance(c, str):
                c = c.strip().lower() in ("true", "yes", "1")
            return Verdict(bool(c) if c is not None else None, str(d.get("what", ""))[:40],
                           str(d.get("caption", ""))[:200], str(d.get("threat", ""))[:8].lower(), raw=text)
        except (json.JSONDecodeError, AttributeError):
            pass
    low = t.lower()
    if re.search(r'"?confirmed"?\s*:\s*true', low):
        return Verdict(True, raw=text)
    if re.search(r'"?confirmed"?\s*:\s*false', low):
        return Verdict(False, raw=text)
    return Verdict(None, error="unparseable verdict", raw=text)


def judge(client: llm.Client, frames: list[bytes], visit: Visit, reasons: list[str], fps: float = 4.0) -> Verdict:
    if not frames:
        return Verdict(None, error="no frames")
    what = visit.raw_label if visit.raw_label == visit.label else f"{visit.label} ({visit.raw_label})"
    text = PROMPT.format(n=len(frames), dt=1.0 / fps, what=what, label=visit.label,
                         reasons=", ".join(r.replace("line:", "crossed ") for r in reasons) or "none")
    content: list[dict] = [{"type": "text", "text": text}]
    for f in frames:
        content.append({"type": "image_url",
                        "image_url": {"url": data_url(f)}})
    try:
        msg = client.chat([{"role": "user", "content": content}], max_tokens=768)
    except llm.Error as e:
        return Verdict(None, error=str(e))
    return parse_verdict(msg.get("content") or "")


class Verifier:
    """One worker thread, a bounded queue: a burst of alerts never queues unbounded GPU work.
    When the queue is full the alert goes out unverified rather than late."""

    def __init__(self, client: llm.Client, grab: Callable[[Job], list[bytes]],
                 on_verdict: Callable[[Job, Verdict], None], queue_max: int = 8, fps: float = 4.0):
        self.client, self.grab, self.on_verdict, self.fps = client, grab, on_verdict, fps
        self.q: queue.Queue[Job | None] = queue.Queue(maxsize=queue_max)
        self.dropped = self.done = self.confirmed = self.rejected = 0
        self.th = threading.Thread(target=self._run, name="verifier", daemon=True)
        self.th.start()

    def submit(self, job: Job) -> bool:
        try:
            self.q.put_nowait(job)
            return True
        except queue.Full:
            self.dropped += 1
            return False

    def pending(self) -> int:
        return self.q.qsize()

    def stop(self) -> None:
        try:
            self.q.put(None, timeout=1)
        except queue.Full:
            pass
        self.th.join(timeout=5)

    def _run(self) -> None:
        while True:
            job = self.q.get()
            if job is None:
                return
            t0 = time.perf_counter()
            t1 = t0
            try:
                job.frames = job.frames or self.grab(job)
                t1 = time.perf_counter()
                v = judge(self.client, job.frames, job.visit, job.reasons, self.fps)
            except Exception as e:  # noqa: BLE001 - a bad frame or reply must not kill the worker
                v = Verdict(None, error=f"{type(e).__name__}: {e}")
            v.grab_ms, v.judge_ms = (t1 - t0) * 1000, (time.perf_counter() - t1) * 1000
            self.done += 1
            self.confirmed += v.confirmed is True
            self.rejected += v.confirmed is False
            self.on_verdict(job, v)
