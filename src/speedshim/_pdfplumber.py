"""Native page interpretation for pdfplumber.

pdfplumber asks pdfminer to turn a page into layout objects, then turns each of
those into a dictionary. The engine in cpp/engine.cpp builds the dictionaries
directly. This module gives it the page, and answers its questions about fonts,
colour spaces and embedded forms and images by asking pdfminer's own classes.
"""

from __future__ import annotations

import sys
import weakref
from types import FunctionType
from unicodedata import normalize

from pdfminer import settings
from pdfminer.cmapdb import IdentityCMap, IdentityCMapByte
from pdfminer.layout import LTFigure, LTImage
from pdfminer.pdfcolor import PREDEFINED_COLORSPACE
from pdfminer.pdffont import PDFCIDFont, PDFFont, PDFUnicodeNotDefined
from pdfminer.pdfinterp import LITERAL_FORM, LITERAL_IMAGE, PDFPageInterpreter
from pdfminer.pdftypes import PDFStream, dict_value, list_value, stream_value
from pdfminer.psparser import LIT
from pdfminer.utils import MATRIX_IDENTITY, mult_matrix
from pdfplumber import page as original
from pdfplumber.page import Page, fix_fontname_bytes
from pdfplumber.utils import decode_text, resolve_all, resolve_and_decode

from . import _pdf, _pdfplumber_text
from ._stats import Stats

class _PageStats(Stats):
    def as_dict(self) -> dict:
        return {**super().as_dict(), "text": _pdfplumber_text.as_dict()}


stats = _PageStats()
_original = Page.parse_objects

# The code the engine stands in for. If someone has replaced any of it, theirs has to run.
_STANDS_IN_FOR = [
    (cls, name, f)
    for cls in (*original.PDFPageAggregatorWithMarkedContent.__mro__[:-1], PDFPageInterpreter)
    for name, f in vars(cls).items()
    if isinstance(f, FunctionType)
] + [(Page, name, vars(Page)[name]) for name in ("process_object", "iter_layout_objects", "point2coord")]
_AGGREGATOR = original.PDFPageAggregatorWithMarkedContent
_ATTRS = frozenset(original.ALL_ATTRS)

# Font answers are kept per open document: {resource manager: {(font id, normal form): _pdf.Font}}
_fonts: weakref.WeakKeyDictionary = weakref.WeakKeyDictionary()


class _FontInfo:
    """Answers the engine's questions about one pdfminer font."""

    def __init__(self, font: PDFFont, unicode_norm: str | None) -> None:
        if font.is_vertical():
            raise _pdf.Unsupported("vertical writing")
        self.font = font
        self.unicode_norm = unicode_norm
        name = resolve_all(font.fontname)
        self.name = fix_fontname_bytes(name) if isinstance(name, bytes) else name
        self.descent = font.get_descent()
        self.multibyte = font.is_multibyte()
        self.decode = font.decode
        # How many bytes make one character code, or 0 to ask decode() each time
        self.code_bytes = 0
        if type(font).decode is PDFFont.decode:
            self.code_bytes = 1
        elif type(font).decode is PDFCIDFont.decode:
            self.code_bytes = {IdentityCMap: 2, IdentityCMapByte: 1}.get(type(font.cmap), 0)

    def glyph(self, cid: int):
        try:
            text = self.font.to_unichr(cid)
            if not isinstance(text, str):
                raise _pdf.Unsupported("character without text")
        except PDFUnicodeNotDefined:
            text = f"(cid:{cid})"
        if self.unicode_norm is not None:
            text = normalize(self.unicode_norm, text)
        return text, self.font.char_width(cid)


class _Resources:
    """One content stream's resources, and the drawing the engine leaves to Python."""

    def __init__(self, page: Page, engine, interpreter: PDFPageInterpreter) -> None:
        self.page = page
        self.engine = engine
        self.interpreter = interpreter

    def font(self, name: str):
        font = self.interpreter.fontmap.get(name)
        if font is None:
            raise _pdf.Unsupported("undefined font")
        cache = _fonts.setdefault(self.page.pdf.rsrcmgr, {})
        key = id(font), self.page.pdf.unicode_norm
        if key not in cache:
            # The native font keeps `font` alive, so its id cannot be reused
            cache[key] = _pdf.Font(_FontInfo(font, self.page.pdf.unicode_norm))
        return cache[key]

    literal = staticmethod(LIT)

    @staticmethod
    def _describe(space):
        return space.name, resolve_and_decode(space.name), space.ncomponents

    def space(self, name: str):
        space = self.interpreter.csmap.get(name)
        return None if space is None else self._describe(space)

    def default_space(self):
        return self._describe(PREDEFINED_COLORSPACE["DeviceGray"])

    def _image(self, name: str, stream: PDFStream, ctm) -> None:
        figure = LTFigure(name, (0, 0, 1, 1), mult_matrix(MATRIX_IDENTITY, ctm))
        image = LTImage(name, stream, (figure.x0, figure.y0, figure.x1, figure.y1))
        image.mcid = self.engine.mcid
        image.tag = self.engine.tag
        self.engine.add("image", self.page.process_object(image))

    def inline_image(self, attrs: dict, data: bytes, ctm) -> None:
        if "W" in attrs and "H" in attrs:
            stream = PDFStream(attrs, data)
            self._image(str(id(stream)), stream, ctm)

    def xobject(self, name: str, ctm, device_ctm) -> None:
        outer = self.interpreter
        if name not in outer.xobjmap:
            return
        xobj = stream_value(outer.xobjmap[name])
        subtype = xobj.get("Subtype")
        if subtype is LITERAL_FORM and "BBox" in xobj:
            matrix = list_value(xobj.get("Matrix", MATRIX_IDENTITY))
            bbox = list_value(xobj["BBox"])
            LTFigure(name, bbox, mult_matrix(matrix, device_ctm))  # raises what pdfminer would
            own = xobj.get("Resources")
            resources = dict_value(own) if own else outer.resources.copy()
            self.engine.end_figure()
            _run(self.page, self.engine, outer.subinterp(), resources, [xobj], mult_matrix(matrix, ctm))
            self.engine.end_figure()
        elif subtype is LITERAL_IMAGE and "Width" in xobj and "Height" in xobj:
            self._image(name, xobj, device_ctm)


def _run(page: Page, engine, interpreter: PDFPageInterpreter, resources, contents, ctm) -> None:
    """PDFPageInterpreter.render_contents, with the engine as the interpreter."""
    interpreter.init_resources(resources)
    streams = []
    for obj in list_value(contents):
        stream = stream_value(obj)
        if stream.objid is None or stream.objid in interpreter.parent_stream_ids:
            raise _pdf.Unsupported("content stream pdfminer would skip")
        interpreter.stream_ids.add(stream.objid)
        streams.append(stream.get_data())
    engine.run(streams, _Resources(page, engine, interpreter), ctm)


def _page_matrix(page_obj):
    """The starting matrix, as in PDFPageInterpreter.process_page."""
    x0, y0, x1, y1 = page_obj.mediabox
    if page_obj.rotate == 90:
        return (0, -1, 1, 0, -y0, x1)
    if page_obj.rotate == 180:
        return (-1, 0, 0, -1, x1, y1)
    if page_obj.rotate == 270:
        return (0, 1, -1, 0, y1, -x0)
    return (1, 0, 0, 1, -x0, -y0)


def native_objects(page: Page) -> dict[str, list]:
    """The page's objects from the engine. Raises if it can't match pdfplumber."""
    engine = _pdf.Engine(
        page.page_number, page.mediabox[0], page.mediabox[1], page.height, page.initial_doctop, decode_text
    )
    interpreter = PDFPageInterpreter(page.pdf.rsrcmgr, None)
    page_obj = page.page_obj
    _run(page, engine, interpreter, page_obj.resources, page_obj.contents, _page_matrix(page_obj))
    return engine.objects


def _customised() -> bool:
    return (
        any(vars(cls).get(name) is not f for cls, name, f in _STANDS_IN_FOR)
        or original.ALL_ATTRS != _ATTRS
        or original.PDFPageAggregatorWithMarkedContent is not _AGGREGATOR
        or original.PDFPageInterpreter is not PDFPageInterpreter
    )


def _parse_objects(self: Page):
    if type(self) is not Page:
        reason = "customised page class"
    elif self.pdf.laparams is not None:
        reason = "laparams set"
    elif hasattr(self, "_layout"):
        reason = "layout already computed"
    elif settings.STRICT:
        reason = "strict mode"
    elif _customised():
        reason = "customised page reading"
    else:
        try:
            objects = native_objects(self)
            stats.fast += 1
            return objects
        except Exception as e:
            reason = e
    stats.handed_over(reason)
    return _original(self)


def install() -> str | None:
    _pdfplumber_text.install()
    # Checks what was there when this module was first imported. Later changes are
    # noticed page by page.
    functions = [*_STANDS_IN_FOR, (Page, "parse_objects", _original)]
    if Page.parse_objects not in (_original, _parse_objects) or any(
        getattr(f, "__globals__", None) is not vars(sys.modules[cls.__module__]) for cls, _, f in functions
    ):
        return "on for text only: page reading already replaced by something else"
    Page.parse_objects = _parse_objects
    return None


def uninstall() -> None:
    _pdfplumber_text.uninstall()
    if Page.parse_objects is _parse_objects:  # otherwise it is someone else's by now
        Page.parse_objects = _original
