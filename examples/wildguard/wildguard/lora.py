"""Alerts and answers over LoRa: compact messages, real airtime, the legal duty cycle.

LoRa is slow and rationed. At SF7/125 kHz a 20-byte payload is on air for
57 ms; at SF12 it is 1.3 s. Europe's 868 MHz sub-band allows 1% duty cycle,
36 s of airtime per hour per device. So messages are short text that a
person can read on a Meshtastic phone app, alerts about the same object are
merged, repeats are held back by a cooldown, and a priority queue decides
what goes out when the budget is tight. Airtime follows the Semtech formula
(SX1276 datasheet / AN1200.13), so the budget is computed, not guessed.

Alert line: !<sev><seq>|<cam>|<zone>|<cls>|<reasons>|<HHMM>|<dur>s|<v>
  !3a7|c2|fence|PER|crawl+wire|2141|14s|V
  sev 1-3, seq two hex digits, v: V verified by the VLM, ? not (yet) checked, X retracted.
"""
from __future__ import annotations

import heapq
import json
import math
import socket
import sys
import threading
import time
import zlib
from collections import deque
from dataclasses import dataclass, field

from .events import SEVERITY, Alert, Visit

CLS = {"person": "PER", "vehicle": "VEH", "wildlife": "ANI"}
REASON = {"restricted": "zone", "crawl": "crawl", "loiter": "loiter", "night": "night"}


def airtime_s(payload: int, sf: int = 7, bw_hz: int = 125_000, cr: int = 1, preamble: int = 8,
              explicit_header: bool = True, crc: bool = True, low_dr_opt: bool | None = None) -> float:
    """Time on air of one LoRa packet. cr: 1..4 for coding rate 4/5..4/8."""
    if low_dr_opt is None:
        low_dr_opt = (2 ** sf) / bw_hz > 0.016   # symbol time above 16 ms: mandatory (SF11/12 at 125 kHz)
    t_sym = (2 ** sf) / bw_hz
    de, ih = int(low_dr_opt), 0 if explicit_header else 1
    num = 8 * payload - 4 * sf + 28 + 16 * int(crc) - 20 * ih
    n_payload = 8 + max(math.ceil(num / (4 * (sf - 2 * de))) * (cr + 4), 0)
    return (preamble + 4.25) * t_sym + n_payload * t_sym


class DutyCycle:
    """Sliding-window airtime budget: at most fraction*window seconds on air in any window."""

    def __init__(self, fraction: float = 0.01, window_s: float = 3600.0):
        self.limit = fraction * window_s
        self.window = window_s
        self.sent: deque[tuple[float, float]] = deque()
        self.used = 0.0

    def _expire(self, now: float) -> None:
        while self.sent and self.sent[0][0] <= now - self.window:
            self.used -= self.sent.popleft()[1]

    def can_send(self, air: float, now: float) -> bool:
        self._expire(now)
        return self.used + air <= self.limit + 1e-9

    def wait_s(self, air: float, now: float) -> float:
        """Seconds until `air` fits."""
        self._expire(now)
        need = self.used + air - self.limit
        if need <= 0:
            return 0.0
        for t, a in self.sent:
            need -= a
            if need <= 0:
                return t + self.window - now
        return self.window

    def record(self, air: float, now: float) -> None:
        self.sent.append((now, air))
        self.used += air

    def left_pct(self, now: float) -> float:
        self._expire(now)
        return max(0.0, 100.0 * (1 - self.used / self.limit)) if self.limit else 0.0


# --- message codec -------------------------------------------------------------------------------------------

def severity(reasons) -> int:
    return max((SEVERITY.get(r.split(":")[0], 1) for r in reasons), default=1)


def alias(name: str, aliases: dict[str, str], n: int = 8) -> str:
    return aliases.get(name, name)[:n]


def encode_alert(v: Visit, reasons: list[str], seq: int, verdict: str = "?", aliases: dict | None = None) -> str:
    aliases = aliases or {}
    rs = []
    for r in sorted(reasons, key=lambda r: (-SEVERITY.get(r.split(":")[0], 1), r)):
        rs.append(alias(r.split(":", 1)[1], aliases) if r.startswith("line:") else REASON.get(r, r))
    zone = alias(v.zone if v.zone != "frame" else "-", aliases)
    hhmm = time.strftime("%H%M", time.localtime(v.t_start))
    sev = severity(reasons)
    return (f"!{sev}{seq & 0xFF:02x}|{alias(v.cam, aliases, 6)}|{zone}|{CLS.get(v.label, v.label[:3].upper())}|"
            f"{'+'.join(rs)}|{hhmm}|{v.duration:.0f}s|{verdict}")


def decode_alert(s: str) -> dict | None:
    if not s.startswith("!"):
        return None
    p = s[1:].split("|")
    if len(p) == 3 and p[2] == "X" and len(p[0]) == 3:  # retraction of an earlier alert
        try:
            return {"retract": int(p[0][1:], 16), "cam": p[1]}
        except ValueError:
            return None
    if len(p) != 8 or len(p[0]) != 3:
        return None
    try:
        return {"severity": int(p[0][0]), "seq": int(p[0][1:], 16), "cam": p[1], "zone": p[2], "cls": p[3],
                "reasons": p[4].split("+") if p[4] else [], "hhmm": p[5], "dur_s": int(p[6].rstrip("s")),
                "verdict": p[7]}
    except ValueError:
        return None


# A preset dictionary of the strings alert lines are made of: zlib finds them in it, so even a 40-byte
# message compresses (plain zlib cannot, there is nothing to back-reference yet).
ZDICT = b"|PER|VEH|ANI|zone|crawl|loiter|night|fence|wire|perimeter|sector|cam|c1|c2|c3|c4|s|V|?|X|!1|!2|!3|"


def pack(text: str, binary: bool = False) -> bytes:
    """Bytes for the air. Text mode is human-readable (Meshtastic, any LoRa chat app); binary mode prefixes a
    byte: 0x00 raw, 0x01 zlib with the alert dictionary, whichever is shorter."""
    raw = text.encode()
    if not binary:
        return raw
    c = zlib.compressobj(9, zlib.DEFLATED, -15, 9, zlib.Z_DEFAULT_STRATEGY, ZDICT)
    z = c.compress(raw) + c.flush()
    return b"\x01" + z if len(z) < len(raw) else b"\x00" + raw


def unpack(data: bytes, binary: bool = False) -> str:
    if not binary:
        return data.decode(errors="replace")
    if data[:1] == b"\x01":
        d = zlib.decompressobj(-15, ZDICT)
        return (d.decompress(data[1:]) + d.flush()).decode(errors="replace")
    return data[1:].decode(errors="replace")


def fragment(data: bytes, mtu: int, msg_id: int) -> list[bytes]:
    """Split for a link with a small MTU (51 B at SF12 under LoRaWAN EU DR0). Header: id, index<<4 | count."""
    body = mtu - 2
    if body <= 0:
        raise ValueError("mtu too small")
    parts = [data[i:i + body] for i in range(0, len(data), body)] or [b""]
    if len(parts) > 15:
        raise ValueError("message too long for 15 fragments")
    return [bytes([msg_id & 0xFF, (i << 4) | len(parts)]) + p for i, p in enumerate(parts)]


class Reassembler:
    def __init__(self, ttl_s: float = 120.0):
        self.parts: dict[int, tuple[float, int, dict[int, bytes]]] = {}
        self.ttl = ttl_s

    def add(self, frag: bytes, now: float) -> bytes | None:
        if len(frag) < 2:
            return None
        mid, idx, cnt = frag[0], frag[1] >> 4, frag[1] & 0x0F
        if cnt == 0 or idx >= cnt:
            return None
        for k in [k for k, (t, _, _) in self.parts.items() if now - t > self.ttl]:
            del self.parts[k]
        t, c, got = self.parts.get(mid, (now, cnt, {}))
        got[idx] = frag[2:]
        if len(got) == c:
            self.parts.pop(mid, None)
            return b"".join(got[i] for i in range(c))
        self.parts[mid] = (t, c, got)
        return None


# --- alert gate: merge, cool down, prioritise ----------------------------------------------------------------

@dataclass(order=True)
class Outgoing:
    prio: int                          # lower goes first: -severity
    t: float
    text: str = field(compare=False)
    key: tuple = field(compare=False, default=())


class Radio:
    """Queues messages, sends them as the duty cycle allows. Transport: stdout, UDP (a simulator or a bridge
    process), or a Meshtastic node over USB serial."""

    def __init__(self, cfg: dict | None = None, clock=time.time):
        cfg = cfg or {}
        self.sf = int(cfg.get("sf", 9))
        self.bw = int(cfg.get("bw_hz", 125_000))
        self.cr = int(cfg.get("cr", 1))
        self.binary = bool(cfg.get("binary", False))
        self.mtu = int(cfg.get("mtu", 200))
        self.duty = DutyCycle(float(cfg.get("duty_cycle", 0.01)), float(cfg.get("window_s", 3600)))
        self.max_age_s = float(cfg.get("max_age_s", 900))   # a queued alert older than this is no longer news
        self.aliases: dict[str, str] = dict(cfg.get("alias", {}))
        self.transport = str(cfg.get("transport", "stdout"))
        self.clock = clock
        self.q: list[Outgoing] = []
        self.lock = threading.Lock()
        self.sent: list[tuple[float, str, float]] = []    # (t, text, airtime), last 100
        self.stats = {"sent": 0, "airtime_s": 0.0, "expired": 0, "deferred": 0}
        self._msg_id = 0
        self._sock = None
        self._mesh = None
        if self.transport.startswith("udp://"):
            host, _, port = self.transport[6:].rpartition(":")
            self._addr = (host or "127.0.0.1", int(port))
            self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        elif self.transport.startswith("meshtastic"):
            try:  # optional dependency: pip install meshtastic
                import meshtastic.serial_interface as msi  # type: ignore
                dev = self.transport.partition(":")[2] or None
                self._mesh = msi.SerialInterface(dev)
            except Exception as e:  # noqa: BLE001
                raise RuntimeError(f"meshtastic transport: {e}") from None

    def airtime(self, text: str) -> float:
        data = pack(text, self.binary)
        frags = fragment(data, self.mtu, 0) if len(data) > self.mtu else [data]
        return sum(airtime_s(len(f), self.sf, self.bw, self.cr) for f in frags)

    def enqueue(self, text: str, severity: int = 1, key: tuple = ()) -> None:
        with self.lock:
            if key:  # a newer message about the same thing replaces a queued one
                self.q = [o for o in self.q if o.key != key]
                heapq.heapify(self.q)
            heapq.heappush(self.q, Outgoing(-severity, self.clock(), text, key))

    def pump(self) -> int:
        """Send what the budget allows, highest severity first. Call often (it never blocks)."""
        n = 0
        now = self.clock()
        while True:
            with self.lock:
                if not self.q:
                    return n
                o = self.q[0]
                if now - o.t > self.max_age_s:
                    heapq.heappop(self.q)
                    self.stats["expired"] += 1
                    continue
                air = self.airtime(o.text)
                if not self.duty.can_send(air, now):
                    self.stats["deferred"] += 1
                    return n
                heapq.heappop(self.q)
                self.duty.record(air, now)
            self._send(o.text)
            self.stats["sent"] += 1
            self.stats["airtime_s"] += air
            self.sent = (self.sent + [(now, o.text, air)])[-100:]
            n += 1

    def _send(self, text: str) -> None:
        if self.transport == "null":
            return
        data = pack(text, self.binary)
        if self._mesh is not None:
            self._mesh.sendText(text)
            return
        frags = fragment(data, self.mtu, self._msg_id) if len(data) > self.mtu else [data]
        self._msg_id = (self._msg_id + 1) & 0xFF
        if self._sock is not None:
            for f in frags:
                self._sock.sendto(json.dumps({"sf": self.sf, "bw": self.bw, "cr": self.cr, "binary": self.binary,
                                              "frag": len(frags) > 1, "hex": f.hex()}).encode(), self._addr)
        else:
            print(f"[lora sf{self.sf} {self.airtime(text) * 1000:.0f} ms] {text}", file=sys.stdout, flush=True)

    def budget(self) -> dict:
        now = self.clock()
        return {"sf": self.sf, "left_pct": round(self.duty.left_pct(now), 1), "queued": len(self.q), **self.stats}


class AlertGate:
    """Alerts about one object that fire together go out as one message; the same (camera, zone, class) does
    not alert again within the cooldown, unless the new alert is more severe."""

    def __init__(self, radio: Radio, cooldown_s: float = 120.0, merge_s: float = 1.5):
        self.radio, self.cooldown, self.merge = radio, cooldown_s, merge_s
        self.pending: dict[tuple[str, int], tuple[float, Visit, set[str]]] = {}
        self.last: dict[tuple[str, str, str], tuple[float, int]] = {}
        self.seq = 0
        self.sent_for: dict[tuple[str, int], int] = {}   # object -> seq, for retractions
        self.suppressed = 0

    def add(self, a: Alert) -> None:
        k = (a.visit.cam, a.visit.track)
        t0, v, rs = self.pending.get(k, (a.t, a.visit, set()))
        if v.zone == "frame" and a.visit.zone != "frame":  # name the zone in the message
            v = a.visit
        rs.add(a.reason)
        self.pending[k] = (t0, v, rs)

    def ready(self, now: float) -> list[tuple[tuple[str, int], Visit, list[str]]]:
        """Merged alerts whose merge window has passed."""
        out = []
        for k, (t0, v, rs) in list(self.pending.items()):
            if now - t0 >= self.merge:
                del self.pending[k]
                out.append((k, v, sorted(rs)))
        return out

    def send(self, k: tuple[str, int], v: Visit, reasons: list[str], verdict: str, now: float) -> str | None:
        sev = severity(reasons)
        ck = (v.cam, v.zone, v.label)
        last = self.last.get(ck)
        if last and now - last[0] < self.cooldown and sev <= last[1]:
            self.suppressed += 1
            return None
        self.last[ck] = (now, sev)
        self.seq = (self.seq + 1) & 0xFF
        self.sent_for[k] = self.seq
        text = encode_alert(v, reasons, self.seq, verdict, self.radio.aliases)
        self.radio.enqueue(text, sev, key=("alert",) + k)
        return text

    def retract(self, k: tuple[str, int], v: Visit) -> str | None:
        """The VLM rejected an alert already sent unverified: say so, once, at low priority."""
        seq = self.sent_for.pop(k, None)
        if seq is None:
            return None
        text = f"!0{seq:02x}|{alias(v.cam, self.radio.aliases, 6)}|X"
        self.radio.enqueue(text, 1, key=("retract",) + k)
        return text
