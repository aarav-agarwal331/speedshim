"""Makes libraries you already use faster, with the same results.

    import speedshim
    speedshim.enable()

Each accelerated library has a module here with ``install()`` and ``uninstall()``.
A shim replaces a slow internal function with a faster equivalent, and hands over
to the original whenever it meets something it does not reproduce exactly.
"""

from __future__ import annotations

import importlib
import sys
from importlib.util import find_spec

from ._stats import Stats
from ._versions import untested

__version__ = "0.2.0"
__all__ = ["disable", "enable", "status"]

# shim name -> (module here, package it needs)
_SHIMS = {
    "pdfplumber": ("_pdfplumber", "pdfplumber"),
    "pdfminer": ("_pdfminer", "pdfminer"),
    "yaml": ("_yaml", "yaml"),
}


def _shim(name: str):
    try:
        module, _ = _SHIMS[name]
    except KeyError:
        raise ValueError(f"unknown library {name!r}; choose from {sorted(_SHIMS)}") from None
    return importlib.import_module(f".{module}", __name__)


def enable(*names: str) -> dict[str, str]:
    """Turn on the named shims, or every one whose library is installed.

    Returns what happened to each: "on", or the reason it was left alone.
    """
    result = {}
    for name in names or _SHIMS:
        if find_spec(_SHIMS[name][1] if name in _SHIMS else name) is None and name in _SHIMS:
            result[name] = "not installed"
        else:
            result[name] = untested(name) or _shim(name).install() or "on"
    return result


def disable(*names: str) -> None:
    """Put the original functions back."""
    for name in names or _SHIMS:
        if name not in _SHIMS or f"{__name__}.{_SHIMS[name][0]}" in sys.modules:
            _shim(name).uninstall()


def status() -> dict[str, dict]:
    """How often each shim did the work, and why it handed over when it didn't."""
    return {
        name: (Stats() if untested(name) else _shim(name).stats).as_dict()
        for name, (_, package) in _SHIMS.items()
        if find_spec(package) is not None
    }
