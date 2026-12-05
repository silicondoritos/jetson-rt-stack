"""SQLite event store: one row per visit, full-text index, optional embeddings.

A visit is written when it is promoted (passed min_visit_s), updated when an
alert fires or a verdict arrives, and finalized when it closes. Rows that were
open when the process died are closed on the next start at their last-seen
time, so a crash loses at most the tail of the visits in flight.

All access goes through one connection guarded by a lock: the event loop, the
verifier thread and the HTTP server share it. WAL mode lets another process
(the `ask` command, sqlite3 shell) read while the service writes.
"""
from __future__ import annotations

import array
import operator
import sqlite3
import threading
import time
import zlib

try:
    import numpy as np
except ImportError:  # the core stays standard-library; numpy only makes vector search fast
    np = None

from .events import Visit

SCHEMA = """
CREATE TABLE IF NOT EXISTS events (
  id        INTEGER PRIMARY KEY,
  cam       TEXT NOT NULL,
  track     INTEGER NOT NULL,
  label     TEXT NOT NULL,       -- site class: person, vehicle, wildlife, ...
  raw_label TEXT NOT NULL,       -- detector label: car, truck, dog, ...
  zone      TEXT NOT NULL,       -- zone name, or 'frame' for the whole image
  t_start   REAL NOT NULL,       -- Unix seconds
  t_end     REAL NOT NULL,
  dur       REAL NOT NULL,
  max_score REAL NOT NULL,
  n         INTEGER NOT NULL,    -- detections in the visit
  flags     TEXT NOT NULL,       -- ' crawl night crossed:fence ' (space-delimited, padded)
  reasons   TEXT NOT NULL,       -- alerts fired, same format
  tags      TEXT NOT NULL,
  severity  INTEGER NOT NULL,
  min_dist  REAL,
  max_dist  REAL,
  text      TEXT NOT NULL,       -- searchable description
  caption   TEXT NOT NULL DEFAULT '',
  verified  INTEGER,             -- VLM verdict: 1 confirmed, 0 rejected, NULL not checked
  clip      TEXT NOT NULL DEFAULT '',
  open      INTEGER NOT NULL DEFAULT 1
);
CREATE INDEX IF NOT EXISTS ev_time ON events(t_start);
CREATE INDEX IF NOT EXISTS ev_zone ON events(zone, label, t_start);
CREATE INDEX IF NOT EXISTS ev_cam  ON events(cam, t_start);
CREATE TABLE IF NOT EXISTS embeddings (
  id    INTEGER NOT NULL REFERENCES events(id) ON DELETE CASCADE,
  model TEXT NOT NULL,           -- a text model and an image model can both index one event
  vec   BLOB NOT NULL,           -- float32, L2-normalized
  crc   INTEGER NOT NULL,        -- crc32 of the text embedded (0 for images): a changed text is re-embedded
  PRIMARY KEY (id, model)
);
CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT);
"""

FTS = """
CREATE VIRTUAL TABLE IF NOT EXISTS events_fts USING fts5(text, content='events', content_rowid='id',
                                                        tokenize='porter unicode61');
CREATE TRIGGER IF NOT EXISTS events_ai AFTER INSERT ON events BEGIN
  INSERT INTO events_fts(rowid, text) VALUES (new.id, new.text);
END;
CREATE TRIGGER IF NOT EXISTS events_ad AFTER DELETE ON events BEGIN
  INSERT INTO events_fts(events_fts, rowid, text) VALUES ('delete', old.id, old.text);
END;
CREATE TRIGGER IF NOT EXISTS events_au AFTER UPDATE OF text ON events BEGIN
  INSERT INTO events_fts(events_fts, rowid, text) VALUES ('delete', old.id, old.text);
  INSERT INTO events_fts(rowid, text) VALUES (new.id, new.text);
END;
"""

COLUMNS = ("id cam track label raw_label zone t_start t_end dur max_score n flags reasons tags severity "
           "min_dist max_dist text caption verified clip open").split()


def _marks(items) -> str:
    return " " + " ".join(sorted(items)) + " " if items else " "


def clip_url(relay: str, cam: str, t0: float, t1: float, pad_s: float = 5.0) -> str:
    """Recorded range around a visit as an HLS VOD playlist on the relay (needs jrt-relay --record)."""
    if not relay:
        return ""
    return f"{relay}/rec/{cam}/index.m3u8?from={int((t0 - pad_s) * 1000)}&to={int((t1 + pad_s) * 1000)}"


def text_crc(text: str) -> int:
    return zlib.crc32(text.encode())


class VecIndex:
    """One model's vectors in memory, for brute-force cosine search.

    numpy: float16 rows (half the memory of float32; 100k x 1024 is 200 MB) scored in float32 blocks.
    Without numpy: array('f') rows and map(operator.mul), a few times faster than a generator expression."""

    BLOCK = 8192

    def __init__(self) -> None:
        self.row: dict[int, int] = {}
        self.ids: list[int] = []
        self.dim = 0
        self.n = 0
        self.mat = None
        self.rows: list[array.array] = []

    def __len__(self) -> int:
        return len(self.row)

    def add(self, eid: int, vec: array.array) -> None:
        if not self.dim:
            self.dim = len(vec)
        if len(vec) != self.dim:   # the model behind a name changed size: the old rows are not comparable
            raise ValueError(f"vector size {len(vec)} != {self.dim}")
        r = self.row.get(eid)
        if np is None:
            if r is None:
                self.row[eid] = len(self.rows)
                self.ids.append(eid)
                self.rows.append(vec)
            else:
                self.rows[r] = vec
            return
        if r is None:
            if self.mat is None or self.n == len(self.mat):
                grown = np.zeros((max(1024, 2 * self.n), self.dim), np.float16)
                if self.mat is not None:
                    grown[:self.n] = self.mat[:self.n]
                self.mat = grown
            r = self.n
            self.n += 1
            self.row[eid] = r
            self.ids.append(eid)
        self.mat[r] = np.frombuffer(vec, np.float32)

    def top(self, q: list[float], candidates: list[int] | None, k: int) -> list[tuple[int, float]]:
        """The k best (id, cosine) among candidates (None: all)."""
        if not self.row or len(q) != self.dim:
            return []
        norm = sum(x * x for x in q) ** 0.5 or 1.0
        if np is None:
            qv = [x / norm for x in q]
            ids = self.ids if candidates is None else [i for i in candidates if i in self.row]
            mul = operator.mul
            scored = [(i, sum(map(mul, qv, self.rows[self.row[i]]))) for i in ids]
            scored.sort(key=lambda t: -t[1])
            return scored[:k]
        qv = np.asarray(q, np.float32) / norm
        if candidates is None:
            rows = np.arange(self.n)
        else:
            rows = np.fromiter((self.row[i] for i in candidates if i in self.row), np.int64)
        if not len(rows):
            return []
        sc = np.empty(len(rows), np.float32)
        contiguous = candidates is None
        for a in range(0, len(rows), self.BLOCK):
            blk = self.mat[a:a + self.BLOCK] if contiguous else self.mat[rows[a:a + self.BLOCK]]
            sc[a:a + len(blk)] = blk[:len(rows) - a].astype(np.float32) @ qv
        best = np.argpartition(-sc, k - 1)[:k] if len(sc) > k else np.arange(len(sc))
        best = best[np.argsort(-sc[best])]
        return [(self.ids[int(rows[b])], float(sc[b])) for b in best]


class Store:
    def __init__(self, path: str = ":memory:", relay: str = ""):
        self.relay = relay
        self.lock = threading.RLock()
        self.db = sqlite3.connect(path, check_same_thread=False, isolation_level=None)
        self.db.row_factory = sqlite3.Row
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.execute("PRAGMA synchronous=NORMAL")
        self.db.execute("PRAGMA foreign_keys=ON")
        self.db.create_function("crc32", 1, lambda t: text_crc(t or ""), deterministic=True)
        cols = [r[1] for r in self.db.execute("PRAGMA table_info(embeddings)")]
        if cols and "crc" not in cols:   # first layout (one vector per event): vectors are recomputable
            self.db.execute("DROP TABLE embeddings")
        self.db.executescript(SCHEMA)
        self.vix: dict[str, VecIndex] = {}
        try:
            self.db.executescript(FTS)
            self.fts = True
        except sqlite3.OperationalError:  # SQLite built without FTS5: search falls back to LIKE
            self.fts = False
        self.recover()

    def recover(self) -> int:
        """Close rows left open by a previous run."""
        with self.lock:
            return self.db.execute("UPDATE events SET open=0 WHERE open=1").rowcount

    def close(self) -> None:
        with self.lock:
            self.db.close()

    # --- writes -----------------------------------------------------------------------------------------------

    def _row(self, v: Visit) -> dict:
        return dict(cam=v.cam, track=v.track, label=v.label, raw_label=v.raw_label, zone=v.zone,
                    t_start=v.t_start, t_end=v.t_last, dur=v.duration, max_score=round(v.max_score, 3), n=v.n,
                    flags=_marks(v.flags), reasons=_marks(v.reasons), tags=_marks(v.tags), severity=v.severity,
                    min_dist=v.min_dist_m, max_dist=v.max_dist_m, text=v.text(), caption=v.caption,
                    verified=v.verified, clip=clip_url(self.relay, v.cam, v.t_start, v.t_last),
                    open=0 if v.closed else 1)

    def save(self, v: Visit) -> int:
        """Insert or update a visit's row; returns its id (also kept in v.db_id)."""
        r = self._row(v)
        with self.lock:
            if v.db_id is None:
                cols = ",".join(r)
                cur = self.db.execute(f"INSERT INTO events ({cols}) VALUES ({','.join('?' * len(r))})",
                                      tuple(r.values()))
                v.db_id = int(cur.lastrowid)
            else:
                sets = ",".join(f"{k}=?" for k in r)
                self.db.execute(f"UPDATE events SET {sets} WHERE id=?", (*r.values(), v.db_id))
        return v.db_id

    def set_embedding(self, eid: int, model: str, vec: list[float], text: str | None = None) -> bool:
        """Store a vector for an event (text: what was embedded, so a later change is noticed).
        False when the event is gone (pruned while the model was working)."""
        norm = sum(x * x for x in vec) ** 0.5 or 1.0
        a = array.array("f", (x / norm for x in vec))
        with self.lock:
            try:
                self.db.execute("INSERT OR REPLACE INTO embeddings(id, model, vec, crc) VALUES (?,?,?,?)",
                                (eid, model, a.tobytes(), text_crc(text) if text is not None else 0))
            except sqlite3.IntegrityError:
                return False
            ix = self.vix.get(model)
            if ix is not None:
                try:
                    ix.add(eid, a)
                except ValueError:
                    del self.vix[model]   # rebuilt from the table on the next search
        return True

    def stale_embeddings(self, model: str, limit: int = 32, skip: set[int] | None = None) -> list[sqlite3.Row]:
        """Closed events with no vector from `model`, or whose text changed since (a caption arrived):
        newest first."""
        rows = self.query("SELECT e.id AS id, e.text AS text FROM events e "
                          "LEFT JOIN embeddings m ON m.id = e.id AND m.model = ? "
                          "WHERE e.open = 0 AND (m.id IS NULL OR m.crc != crc32(e.text)) "
                          "ORDER BY e.t_start DESC LIMIT ?", (model, limit + len(skip or ())))
        return [r for r in rows if not skip or r["id"] not in skip][:limit]

    def prune(self, older_than_days: float, now: float | None = None) -> int:
        cutoff = (now or time.time()) - older_than_days * 86400
        with self.lock:
            n = self.db.execute("DELETE FROM events WHERE t_end < ? AND open=0", (cutoff,)).rowcount
            if n:
                self.vix.clear()
            return n

    # --- reads ------------------------------------------------------------------------------------------------

    def query(self, sql: str, params: tuple | list = ()) -> list[sqlite3.Row]:
        with self.lock:
            return self.db.execute(sql, params).fetchall()

    def get(self, eid: int) -> dict | None:
        rows = self.query("SELECT * FROM events WHERE id=?", (eid,))
        return row_dict(rows[0]) if rows else None

    def embeddings(self, ids: list[int], model: str) -> dict[int, array.array]:
        out: dict[int, array.array] = {}
        for i in range(0, len(ids), 500):
            chunk = ids[i:i + 500]
            q = f"SELECT id, vec FROM embeddings WHERE model=? AND id IN ({','.join('?' * len(chunk))})"
            for r in self.query(q, (model, *chunk)):
                a = array.array("f")
                a.frombytes(r["vec"])
                out[r["id"]] = a
        return out

    def index(self, model: str) -> VecIndex:
        """The in-memory vector index for a model, loaded from the table on first use."""
        with self.lock:
            ix = self.vix.get(model)
            if ix is None:
                ix = VecIndex()
                for r in self.db.execute("SELECT id, vec FROM embeddings WHERE model=? ORDER BY id", (model,)):
                    a = array.array("f")
                    a.frombytes(r["vec"])
                    if ix.dim and len(a) != ix.dim:
                        continue
                    ix.add(r["id"], a)
                self.vix[model] = ix
            return ix

    def nearest(self, model: str, q: list[float], candidates: list[int] | None, k: int) -> list[tuple[int, float]]:
        with self.lock:
            return self.index(model).top(q, candidates, k)

    def meta(self, k: str, v: str | None = None) -> str | None:
        with self.lock:
            if v is not None:
                self.db.execute("INSERT OR REPLACE INTO meta(k, v) VALUES (?,?)", (k, v))
                return v
            r = self.db.execute("SELECT v FROM meta WHERE k=?", (k,)).fetchone()
            return r[0] if r else None


def row_dict(r: sqlite3.Row) -> dict:
    d = {k: r[k] for k in r.keys()}
    for k in ("flags", "reasons", "tags"):
        if k in d:
            d[k] = d[k].split()
    return d
