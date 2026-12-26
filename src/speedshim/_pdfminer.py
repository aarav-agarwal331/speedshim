"""Faster content-stream parsing for pdfminer.six."""

from __future__ import annotations

from pdfminer import pdfinterp, settings
from pdfminer.pdftypes import PDFStream, stream_value
from pdfminer.psparser import KWD, LIT, PSEOF, PSBaseParser

from . import _pdf
from ._stats import Stats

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
        stats.handed_over(e)
        return _original(streams)
    stats.fast += 1
    return reader


def install() -> None:
    pdfinterp.PDFContentParser = _parser
    PSBaseParser.nexttoken = _nexttoken


def uninstall() -> None:
    pdfinterp.PDFContentParser = _original
    PSBaseParser.nexttoken = _original_nexttoken
