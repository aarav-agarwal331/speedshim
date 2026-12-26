from __future__ import annotations

from collections import Counter


class Stats:
    """Counts calls served by a shim, and hand-overs to the original by reason."""

    def __init__(self) -> None:
        self.fast = 0
        self.fallback: Counter[str] = Counter()

    def handed_over(self, reason: str | Exception) -> None:
        if isinstance(reason, Exception):
            reason = str(reason) or type(reason).__name__
        # A message can quote the PDF, so neither its length nor the number of
        # different ones may be left to whoever made the file
        reason = reason[:100]
        if reason not in self.fallback and len(self.fallback) >= 200:
            reason = "other"
        self.fallback[reason] += 1

    def as_dict(self) -> dict:
        return {"fast": self.fast, "fallback": dict(self.fallback)}
