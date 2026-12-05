"""A stand-in OpenAI-compatible server for tests: chat (with tool calls and images) and embeddings.

Behaviour is scripted per test through `FakeAI.chat_fn(body) -> message dict`; requests are recorded.
`embed_fn(body) -> HTTP status or None` makes /embeddings fail on demand. Image inputs (data: URLs) are
embedded from the words inside the fake JPEG, so a test can say what a crop "shows".
"""
from __future__ import annotations

import base64
import hashlib
import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class FakeAI:
    def __init__(self, chat_fn=None, dim: int = 16, embed_fn=None):
        self.requests: list[tuple[str, dict]] = []
        self.chat_fn = chat_fn or (lambda body: {"role": "assistant", "content": "ok"})
        self.embed_fn = embed_fn or (lambda body: None)
        self.dim = dim
        fake = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_POST(self):  # noqa: N802
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                fake.requests.append((self.path, body))
                if self.path.endswith("/chat/completions"):
                    out = {"choices": [{"message": fake.chat_fn(body)}]}
                elif self.path.endswith("/embeddings"):
                    status = fake.embed_fn(body)
                    if status:
                        self.send_response(status)
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    out = {"data": [{"index": i, "embedding": fake.vec(t)} for i, t in enumerate(body["input"])]}
                else:
                    self.send_response(404)
                    self.end_headers()
                    return
                data = json.dumps(out).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.url = f"http://127.0.0.1:{self.srv.server_address[1]}/v1"
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def vec(self, text: str) -> list[float]:
        """Bag-of-words hashing: texts sharing words get similar vectors."""
        if text.startswith("data:image/"):
            text = base64.b64decode(text.split(",", 1)[1]).strip(b"\xff\xd8\xd9 ").decode("latin-1")
        v = [0.0] * self.dim
        for w in text.lower().replace(",", " ").split():
            h = int(hashlib.md5(w.encode()).hexdigest(), 16)
            v[h % self.dim] += 1.0
        return v

    def close(self) -> None:
        self.srv.shutdown()
        self.srv.server_close()


def images_in(body: dict) -> int:
    n = 0
    for m in body.get("messages", []):
        if isinstance(m.get("content"), list):
            n += sum(1 for c in m["content"] if c.get("type") == "image_url")
    return n
