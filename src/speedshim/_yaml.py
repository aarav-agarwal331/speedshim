"""Sends PyYAML's safe_load to the libyaml parser that PyYAML already ships.

PyYAML leaves its C parser off unless you ask for CSafeLoader by name. The two
build the same objects, but word their errors differently and disagree on a few
odd documents, so anything the C parser rejects goes back to the Python one.
"""

from __future__ import annotations

import re

import yaml

from ._stats import Stats

stats = Stats()
_original = (yaml.safe_load, yaml.safe_load_all)


# Where the two parsers can disagree, found by running both over the YAML test suite:
# tabs, byte order marks, directives, tags, and "#" straight after a block scalar's
# "|" or ">". Also a "?" inside a flow collection, checked separately below.
_ODD = r"[\t\ufeff]|^%|(?:^|[\s\[{,:-])!|[|>][-+0-9]*#"
_ODD_TEXT = re.compile(_ODD, re.MULTILINE)
_ODD_BYTES = re.compile(_ODD.replace(r"\ufeff", "").encode() + rb"|\xef\xbb\xbf|\xff\xfe|\xfe\xff", re.MULTILINE)


def _differs(data) -> bool:
    if isinstance(data, str):
        return bool(_ODD_TEXT.search(data)) or "?" in data and ("[" in data or "{" in data)
    return bool(_ODD_BYTES.search(data)) or b"?" in data and (b"[" in data or b"{" in data)


class _Reread:
    """A stream that was already read, for the Python loader to read again."""

    def __init__(self, data, name) -> None:
        self._data = data
        if name is not None:
            self.name = name

    def read(self, size=-1):
        data, self._data = self._data, self._data[:0]
        if size is not None and 0 <= size < len(data):
            data, self._data = data[:size], data[size:]
        return data


def _customised() -> bool:
    """Whether someone registered tags on SafeLoader, which CSafeLoader won't have."""
    safe, native = yaml.SafeLoader, yaml.CSafeLoader
    return any(
        getattr(safe, table) != getattr(native, table)
        for table in ("yaml_constructors", "yaml_multi_constructors", "yaml_implicit_resolvers", "yaml_path_resolvers")
    )


def _load(stream):
    """Every document in `stream`, or None and a stream for the Python loader."""
    if _customised():
        stats.fallback["custom tags on SafeLoader"] += 1
        return None, stream
    again = stream
    if not isinstance(stream, (str, bytes)):
        data = stream.read()
        again, stream = _Reread(data, getattr(stream, "name", None)), data
    if _differs(stream):
        stats.fallback["syntax the parsers disagree on"] += 1
        return None, again
    try:
        documents = list(yaml.load_all(stream, Loader=yaml.CSafeLoader))
    except Exception:
        stats.fallback["rejected by the C parser"] += 1
        return None, again
    return documents, again


def safe_load(stream):
    documents, stream = _load(stream)
    if documents is None or len(documents) > 1:  # more than one is an error in safe_load
        return _original[0](stream)
    stats.fast += 1
    return documents[0] if documents else None


def safe_load_all(stream):
    documents, stream = _load(stream)
    if documents is None:
        yield from _original[1](stream)
    else:
        stats.fast += 1
        yield from documents


def install() -> str | None:
    if not yaml.__with_libyaml__:
        return "this PyYAML was built without libyaml"
    yaml.safe_load, yaml.safe_load_all = safe_load, safe_load_all
    return None


def uninstall() -> None:
    yaml.safe_load, yaml.safe_load_all = _original
