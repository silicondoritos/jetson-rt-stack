"""WildGuard: off-grid perimeter and wildlife monitoring on top of jrt_toolkit.

Tracked objects (jrt-track) become events (who, where, when, how long, what
rule) in a local SQLite store. Questions are answered by calling a fixed set
of query tools, so every number in an answer was computed, not generated.
Optional model stages plug in through OpenAI-compatible endpoints: a VLM that
verifies alerts on a keyframe, an embedding model for semantic search, an LLM
that turns questions into tool calls and tool results into prose. Answers and
alerts go out over LoRa within the regional duty-cycle budget.

The core needs only the Python standard library (3.10+; TOML configs need
3.11+ or the `tomli` package).
"""

__version__ = "0.1.0"
