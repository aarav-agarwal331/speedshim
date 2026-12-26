"""Which releases have been compared with the shims.

Others are left alone, because a change inside a library could change what "the same
result" means. This has to be known before a shim is imported: the shims read their
library's internals, and those may not exist in another release.
"""

from __future__ import annotations

import importlib

_TESTED = {
    "pdfminer": ("pdfminer.six", {"20251230", "20260107"}),
    "pdfplumber": ("pdfplumber", {"0.11.9", "0.11.10", "0.11.11"}),
}
_NEEDS = {"pdfminer": ["pdfminer"], "pdfplumber": ["pdfplumber", "pdfminer"]}


def untested(shim: str) -> str | None:
    """Why the shim must not be used with the installed libraries, if so."""
    for module in _NEEDS.get(shim, []):
        name, tested = _TESTED[module]
        version = getattr(importlib.import_module(module), "__version__", "unknown")
        if version not in tested:
            return f"untested {name} version {version}"
    return None
