"""wildguard: run the service, ask questions, try it on synthetic history, plan radio airtime.

  python -m wildguard run   site.toml [--http 127.0.0.1:8090]
  python -m wildguard ask   site.toml "how many vehicles in sector 4 this week compared to last?"
  python -m wildguard demo  [--days 28] [--db PATH]        synthetic history + the example questions
  python -m wildguard airtime --bytes 40 [--sf 9]
  python -m wildguard lora-sim [--listen 127.0.0.1:9700]    receive what `run` sends over udp://
  python -m wildguard reindex site.toml                    embed events with no vector, or a changed text
"""
from __future__ import annotations

import argparse
import json
import signal
import socket
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from . import __version__, config, llm, lora, service, store, synth, tools

HERE = Path(__file__).resolve().parent.parent


def _clients(site: config.Site) -> tuple[llm.Client | None, ...]:
    """llm, vlm, embed, clip: each None when its [models.*] section is absent."""
    m = site.models
    return tuple(llm.Client.from_cfg(m.get(k)) for k in ("llm", "vlm", "embed", "clip"))


def serve_http(addr: str, ctx: tools.Ctx, chat: llm.Client | None) -> ThreadingHTTPServer:
    """A small JSON API: /api/ask?q=  /api/events?limit=&period=  /api/status  /api/radio"""
    host, _, port = addr.rpartition(":")

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):  # quiet
            pass

        def _json(self, code: int, obj) -> None:
            body = json.dumps(obj, default=str).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):  # noqa: N802
            u = urllib.parse.urlparse(self.path)
            q = {k: v[-1] for k, v in urllib.parse.parse_qs(u.query).items()}
            if u.path == "/api/ask" and q.get("q"):
                return self._json(200, llm.ask(ctx, q["q"][:500], chat))
            if u.path == "/api/events":
                return self._json(200, tools.list_events(ctx, limit=int(q.get("limit", 20)), order="recent",
                                                         period=q.get("period", "last 24 hours")))
            if u.path == "/api/status":
                return self._json(200, tools.status(ctx))
            return self._json(404, {"error": "try /api/ask?q=..., /api/events, /api/status"})

    srv = ThreadingHTTPServer((host or "127.0.0.1", int(port)), H)
    threading.Thread(target=srv.serve_forever, name="http", daemon=True).start()
    return srv


def cmd_run(a) -> int:
    site = config.load(a.site)
    st = store.Store(a.db or site.db, site.relay)
    chat, vlm, emb, clip = _clients(site)
    if a.no_verify:
        vlm = None
    svc = service.Service(site, st, vlm=vlm, embedder=emb, clip=clip)
    stop = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    cams = ", ".join(f"{c.name}<{c.objects}" for c in site.cameras if c.objects)
    print(f"wildguard {__version__}: {site.name}, {cams}; db {a.db or site.db}; verifier "
          f"{vlm.model if vlm else 'off'}; text vectors {emb.model if emb else 'off'}; image vectors "
          f"{clip.model if clip else 'off'}; radio {svc.radio.transport} SF{svc.radio.sf}", file=sys.stderr)
    srv = serve_http(a.http, svc.ctx, chat) if a.http else None
    if srv:
        print(f"http://{a.http}/api/ask?q=...", file=sys.stderr)

    def report():
        while not stop.wait(a.stats):
            print("stats " + json.dumps(svc.live()), file=sys.stderr)
    threading.Thread(target=report, daemon=True).start()
    service.run(svc, stop)
    if srv:
        srv.shutdown()
    st.close()
    return 0


def cmd_ask(a) -> int:
    site = config.load(a.site)
    st = store.Store(a.db or site.db, site.relay)
    chat, _, emb, clip = _clients(site)
    ctx = tools.Ctx(site, st, embedder=emb, clip=clip)
    r = llm.ask(ctx, a.question, chat if not a.no_llm else None)
    if a.json:
        print(json.dumps(r, indent=2, default=str))
    else:
        print(r["answer"])
        print(f"[radio {len(r['short'])} B] {r['short']}")
    return 0


DEMO_QUESTIONS = [
    "How many vehicles in sector 4 this week compared to last week?",
    "Anyone crawling near the fence last night?",
    "Find a white pickup",
    "Anything unusual last night?",
    "When are elephants most active at the waterhole this week?",
    "How many people at the waterhole yesterday?",
    "Show restricted zone alerts last night",
    "Status",
]


def cmd_demo(a) -> int:
    site = config.load(a.site or HERE / "site.example.toml")
    db = a.db or ":memory:"
    st = store.Store(db, site.relay)
    t0 = time.perf_counter()
    g = synth.generate(site, st, days=a.days)
    dt = time.perf_counter() - t0
    print(f"{g['days']} days of synthetic history for {site.name}: {g['frames']:,} object frames -> "
          f"{g['events']:,} events, {g['alerts']} alerts, {g['radio_sent']} radio messages "
          f"({g['radio_airtime_s']} s airtime) in {dt:.1f} s\n")
    chat, _, emb, clip = _clients(site)
    ctx = tools.Ctx(site, st, embedder=emb, clip=clip)
    radio = lora.Radio(site.lora)
    for q in a.questions or DEMO_QUESTIONS:
        t0 = time.perf_counter()
        r = llm.ask(ctx, q, chat)
        ms = (time.perf_counter() - t0) * 1000
        call = r["calls"][0]
        args = {k: v for k, v in call["args"].items() if k != "period"}
        print(f"Q: {q}\n   -> {call['tool']}({json.dumps(args)}) [{r['source']}, {ms:.0f} ms]")
        print("   " + r["answer"].replace("\n", "\n   "))
        air = radio.airtime(r["short"]) * 1000
        print(f"   radio ({len(r['short'])} B, {air:.0f} ms at SF{radio.sf}): {r['short']}\n")
    return 0


def cmd_airtime(a) -> int:
    budget = a.duty * 3600
    print(f"{'SF':>3} {'bytes':>6} {'airtime':>10} {'per hour at ' + format(a.duty * 100, 'g') + '%':>18}")
    for sf in ([a.sf] if a.sf else range(7, 13)):
        t = lora.airtime_s(a.bytes, sf, a.bw, a.cr)
        print(f"{sf:>3} {a.bytes:>6} {t * 1000:>8.1f} ms {int(budget // t):>18}")
    return 0


def cmd_lora_sim(a) -> int:
    host, _, port = a.listen.rpartition(":")
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((host or "127.0.0.1", int(port)))
    rs = lora.Reassembler()
    duty = lora.DutyCycle(a.duty)
    print(f"lora-sim on {a.listen}", file=sys.stderr)
    while True:
        m = json.loads(s.recv(65536))
        data = bytes.fromhex(m["hex"])
        air = lora.airtime_s(len(data), m["sf"], m["bw"], m["cr"])
        now = time.time()
        duty.record(air, now)
        if m.get("frag"):
            data = rs.add(data, now)
            if data is None:
                continue
        text = lora.unpack(data, m.get("binary", False))
        d = lora.decode_alert(text)
        print(f"{time.strftime('%H:%M:%S')} {air * 1000:6.0f} ms  budget {duty.left_pct(now):5.1f}%  {text}"
              + (f"   {d}" if d and a.verbose else ""), flush=True)


def cmd_reindex(a) -> int:
    site = config.load(a.site)
    emb = _clients(site)[2]
    if emb is None:
        print("no [models.embed] in the site config", file=sys.stderr)
        return 2
    st = store.Store(a.db or site.db, site.relay)
    n = 0
    while rows := st.stale_embeddings(emb.model, 64):
        for r, v in zip(rows, emb.embed([r["text"] for r in rows]), strict=True):
            st.set_embedding(r["id"], emb.model, v, r["text"])
        n += len(rows)
    print(f"embedded {n} events with {emb.model}")
    st.close()
    return 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="wildguard", description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument("--version", action="version", version=__version__)
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="receive objects, build events, verify, alert")
    r.add_argument("site")
    r.add_argument("--db")
    r.add_argument("--http", help="HOST:PORT for the JSON API")
    r.add_argument("--no-verify", action="store_true")
    r.add_argument("--stats", type=float, default=60.0, help="seconds between stats lines")
    r.set_defaults(fn=cmd_run)
    q = sub.add_parser("ask", help="answer a question from the event store")
    q.add_argument("site")
    q.add_argument("question")
    q.add_argument("--db")
    q.add_argument("--json", action="store_true")
    q.add_argument("--no-llm", action="store_true")
    q.set_defaults(fn=cmd_ask)
    d = sub.add_parser("demo", help="synthetic history, then the example questions")
    d.add_argument("--site")
    d.add_argument("--db")
    d.add_argument("--days", type=int, default=28)
    d.add_argument("questions", nargs="*")
    d.set_defaults(fn=cmd_demo)
    t = sub.add_parser("airtime", help="LoRa time on air and messages per hour")
    t.add_argument("--bytes", type=int, default=40)
    t.add_argument("--sf", type=int)
    t.add_argument("--bw", type=int, default=125_000)
    t.add_argument("--cr", type=int, default=1)
    t.add_argument("--duty", type=float, default=0.01)
    t.set_defaults(fn=cmd_airtime)
    s = sub.add_parser("lora-sim", help="print what the service sends over a udp:// transport")
    s.add_argument("--listen", default="127.0.0.1:9700")
    s.add_argument("--duty", type=float, default=0.01)
    s.add_argument("-v", "--verbose", action="store_true")
    s.set_defaults(fn=cmd_lora_sim)
    x = sub.add_parser("reindex", help="embed events missing an embedding")
    x.add_argument("site")
    x.add_argument("--db")
    x.set_defaults(fn=cmd_reindex)
    a = p.parse_args(argv)
    try:
        return a.fn(a)
    except (FileNotFoundError, ValueError, RuntimeError, KeyError) as e:
        print(f"wildguard: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
