from __future__ import annotations

from collections import Counter


class Stats:
    """Counts calls served by a shim, and hand-overs to the original by reason."""

    def __init__(self) -> None:
        self.fast = 0
        self.fallback: Counter[str] = Counter()

    def as_dict(self) -> dict:
        return {"fast": self.fast, "fallback": dict(self.fallback)}
