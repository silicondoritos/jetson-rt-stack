"""OpenAI-compatible model endpoints, and question answering on top of the tools.

Works with anything that speaks /v1/chat/completions and /v1/embeddings: an
NVIDIA NIM (Cosmos-Reason2, Nemotron Nano, embedding NIMs), vLLM, llama.cpp
server, Ollama, or a hosted endpoint. Standard library only (urllib).

The language model never states a number it did not get from a tool: its
answer is checked against the tool results, and if any number in the prose
cannot be found there, the templated answer is returned instead.
"""
from __future__ import annotations

import json
import re
import time
import urllib.error
import urllib.request

from . import answer, intent, tools

THINK = re.compile(r"<think>.*?</think>", re.S)


class Error(RuntimeError):
    def __init__(self, msg: str, status: int | None = None):
        super().__init__(msg)
        self.status = status   # HTTP status; None: unreachable, timed out, or a malformed reply

    @property
    def permanent(self) -> bool:
        """The request itself was refused (4xx other than rate limiting): retrying it will not help."""
        return self.status is not None and 400 <= self.status < 500 and self.status not in (408, 429)


class Client:
    def __init__(self, url: str, model: str, api_key: str = "", timeout: float = 60.0, cfg: dict | None = None):
        self.url = url.rstrip("/")
        self.model = model
        self.api_key = api_key
        self.timeout = timeout
        self.cfg = cfg or {}   # the model's site-config section (dimensions, queue, margin, ...)

    @classmethod
    def from_cfg(cls, cfg: dict | None) -> "Client | None":
        if not cfg or not cfg.get("url") or not cfg.get("model"):
            return None
        key = cfg.get("api_key", "")
        if key.startswith("$"):
            import os
            key = os.environ.get(key[1:], "")
        return cls(cfg["url"], cfg["model"], key, float(cfg.get("timeout", 60)), cfg)

    def _post(self, path: str, body: dict) -> dict:
        req = urllib.request.Request(self.url + path, data=json.dumps(body).encode(), method="POST",
                                     headers={"Content-Type": "application/json",
                                              **({"Authorization": f"Bearer {self.api_key}"} if self.api_key else {})})
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                return json.loads(r.read())
        except urllib.error.HTTPError as e:
            with e:
                detail = e.read()[:300]
            raise Error(f"{self.url}{path}: HTTP {e.code} {detail!r}", e.code) from None
        except (urllib.error.URLError, TimeoutError, OSError, json.JSONDecodeError) as e:
            raise Error(f"{self.url}{path}: {e}") from None

    def chat(self, messages: list[dict], tools_spec: list[dict] | None = None, max_tokens: int = 512,
             temperature: float = 0.0, **extra) -> dict:
        body = {"model": self.model, "messages": messages, "max_tokens": max_tokens, "temperature": temperature,
                **extra}
        if tools_spec:
            body["tools"] = tools_spec
            body["tool_choice"] = "auto"
        r = self._post("/chat/completions", body)
        try:
            msg = r["choices"][0]["message"]
        except (KeyError, IndexError, TypeError):
            raise Error(f"unexpected response: {str(r)[:300]}") from None
        if isinstance(msg.get("content"), str):
            msg["content"] = THINK.sub("", msg["content"]).strip()
        return msg

    def embed(self, texts: list[str], input_type: str = "passage") -> list[list[float]]:
        """Vectors for texts, or for images given as data: URLs (NV-CLIP takes both in one list).
        input_type '' leaves the field out (CLIP-style models have one encoder per modality, not two roles)."""
        body: dict = {"model": self.model, "input": texts, "encoding_format": "float"}
        if input_type:  # NVIDIA retrieval NIMs want query/passage; other servers ignore unknown fields
            body["input_type"] = input_type
        if self.cfg.get("dimensions"):  # Matryoshka models (nv-embedqa-1b-v2): shorter vectors, less memory
            body["dimensions"] = int(self.cfg["dimensions"])
        r = self._post("/embeddings", body)
        try:
            return [d["embedding"] for d in sorted(r["data"], key=lambda d: d.get("index", 0))]
        except (KeyError, TypeError):
            raise Error(f"unexpected embeddings response: {str(r)[:300]}") from None


# --- grounding -----------------------------------------------------------------------------------------------

NUM = re.compile(r"(?<![\w.])-?\d+(?:\.\d+)?")


def _numbers(obj, out: set[str]) -> set[str]:
    if isinstance(obj, bool) or obj is None:
        return out
    if isinstance(obj, (int, float)):
        x = float(obj)
        for v in (x, abs(x)):
            out.add(f"{v:.0f}")
            out.add(f"{v:.1f}".rstrip("0").rstrip("."))
            out.add(f"{v:.2f}".rstrip("0").rstrip("."))
        return out
    if isinstance(obj, str):
        for m in NUM.findall(obj):
            _numbers(float(m), out)
        return out
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k in ("t_start", "t_end", "t", "t0", "t1"):
                if isinstance(v, (int, float)):
                    _numbers(answer.when(v), out)
                    _numbers(time.strftime("%Y-%m-%d %H:%M %d", time.localtime(v)), out)
                continue
            _numbers(v, out)
        return out
    if isinstance(obj, (list, tuple)):
        for v in obj:
            _numbers(v, out)
    return out


def ungrounded(text: str, results: list[dict], question: str = "") -> list[str]:
    """Numbers in `text` that appear in neither the tool results nor the question."""
    have = _numbers(results, set())
    _numbers(question, have)
    bad = []
    for m in NUM.findall(text):
        v = float(m)
        if f"{v:.0f}" in have and abs(v - round(v)) < 1e-9 or m.lstrip("-") in have:
            continue
        if f"{v:.1f}".rstrip("0").rstrip(".") in have or f"{v:.2f}".rstrip("0").rstrip(".") in have:
            continue
        bad.append(m)
    return bad


# --- asking --------------------------------------------------------------------------------------------------

SYSTEM = """You answer questions about a monitored site using only the tools.
Site: {site}. Cameras: {cams}. Zones: {zones}. Classes: {classes}. Local time now: {now}.
Rules: call a tool for every fact. Never compute, estimate or invent a number: quote the numbers the tools return.
"Sightings" are tracked visits, not unique individuals; say so if asked how many individuals.
Answer in at most three short sentences; include clip links only if asked."""


def ask(ctx: tools.Ctx, question: str, llm: Client | None = None, max_rounds: int = 3) -> dict:
    """Answer a question. With an LLM: it plans tool calls and words the answer, checked for grounding.
    Without one (or when it fails): rule-based parse, one tool call, templated answer."""
    now = ctx.now()
    if llm is not None:
        try:
            return _ask_llm(ctx, question, llm, max_rounds, now)
        except Error as e:
            fallback = _ask_rules(ctx, question, now)
            fallback["llm_error"] = str(e)
            return fallback
    return _ask_rules(ctx, question, now)


def _ask_rules(ctx: tools.Ctx, question: str, now: float) -> dict:
    it = intent.parse(question, ctx.site)
    r = tools.call(ctx, it.tool, it.args)
    return {"answer": answer.render(r, now), "short": answer.short(r, now), "calls": [{"tool": it.tool,
            "args": it.args}], "results": [r], "source": "rules"}


def _ask_llm(ctx: tools.Ctx, question: str, llm: Client, max_rounds: int, now: float) -> dict:
    s = ctx.site
    msgs: list[dict] = [
        {"role": "system", "content": SYSTEM.format(
            site=s.name, cams=", ".join(c.name for c in s.cameras), zones=", ".join(s.zone_names()) or "none",
            classes=", ".join(sorted(set(s.classes.values()))), now=time.strftime("%a %Y-%m-%d %H:%M",
                                                                                  time.localtime(now)))},
        {"role": "user", "content": question},
    ]
    calls, results = [], []
    spec = tools.specs(s)
    for _ in range(max_rounds):
        msg = llm.chat(msgs, spec)
        tcs = msg.get("tool_calls") or []
        if not tcs:
            break
        msgs.append({"role": "assistant", "content": msg.get("content") or "", "tool_calls": tcs})
        for tc in tcs:
            fn = tc.get("function", {})
            try:
                args = json.loads(fn.get("arguments") or "{}")
            except json.JSONDecodeError:
                args = {}
            if "period" not in args:
                args["period"] = question  # the model often leaves the period implicit
            r = tools.call(ctx, fn.get("name", ""), args)
            calls.append({"tool": fn.get("name"), "args": args})
            results.append(r)
            msgs.append({"role": "tool", "tool_call_id": tc.get("id", ""), "content": json.dumps(_for_model(r))})
    else:
        msg = llm.chat(msgs)  # out of rounds: ask for the answer without tools

    if not results:  # the model answered without looking anything up: not acceptable
        out = _ask_rules(ctx, question, now)
        out["source"] = "rules (model called no tool)"
        return out
    text = (msg.get("content") or "").strip()
    bad = ungrounded(text, results, question)
    last = results[-1]
    out = {"calls": calls, "results": results, "short": answer.short(last, now)}
    if not text or bad:
        out.update(answer=answer.render(last, now), source="rules (model answer rejected)", ungrounded=bad,
                   model_answer=text)
    else:
        out.update(answer=text, source="llm")
    return out


def _for_model(r: dict) -> dict:
    """Tool result as the model sees it: times as local clock strings, so it never has to convert epochs."""
    def conv(o):
        if isinstance(o, dict):
            d = {}
            for k, v in o.items():
                if k in ("t_start", "t_end", "t") and isinstance(v, (int, float)):
                    d["time"] = answer.when(v)
                elif k == "clip" and not v:
                    continue
                else:
                    d[k] = conv(v)
            return d
        if isinstance(o, list):
            return [conv(x) for x in o]
        return o
    return conv(r)
