"""Faster content-stream parsing for pdfminer.six."""

from __future__ import annotations

import pdfminer
from pdfminer import pdfinterp, settings
from pdfminer.pdftypes import PDFStream, stream_value
from pdfminer.psparser import KWD, LIT, PSEOF, PSBaseParser

from . import _pdf
from ._stats import Stats

# Releases whose output has been compared with ours. Others are left alone,
# because a change inside pdfminer could change what "the same result" means.
TESTED = {"20251230", "20260107"}

stats = Stats()
_original = pdfinterp.PDFContentParser
_original_nexttoken = PSBaseParser.nexttoken
_nexttoken = _pdf.token_method(_original_nexttoken, PSBaseParser._parse_main, LIT, KWD)


class _TokenReader:
    """Stands in for PDFContentParser, whose only caller uses nextobject()."""

    def __init__(self, objects: list) -> None:
        self._objects = iter(objects)

    def nextobject(self):
        for obj in self._objects:
            return (0, obj)
        raise PSEOF("Unexpected EOF")


def _parser(streams):
    if settings.STRICT:
        return _original(streams)
    try:
        data = [stream_value(s).get_data() for s in streams]
        reader = _TokenReader(_pdf.tokens(data, LIT, KWD, PDFStream))
    except Exception as e:
        stats.fallback[str(e) or type(e).__name__] += 1
        return _original(streams)
    stats.fast += 1
    return reader


def unsupported() -> str | None:
    version = pdfminer.__version__
    return None if version in TESTED else f"untested pdfminer.six version {version}"


def install() -> str | None:
    reason = unsupported()
    if reason is None:
        pdfinterp.PDFContentParser = _parser
        PSBaseParser.nexttoken = _nexttoken
    return reason


def uninstall() -> None:
    pdfinterp.PDFContentParser = _original
    PSBaseParser.nexttoken = _original_nexttoken
