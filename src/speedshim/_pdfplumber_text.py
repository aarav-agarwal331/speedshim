"""Native words and text for pdfplumber.

Replaces the functions in pdfplumber.utils.text that turn characters into words,
text maps and strings. The work is in cpp/text.cpp. This module collects the
arguments the way the originals do, and runs the originals when it can't help.
"""

from __future__ import annotations

import functools
import inspect
import sys

from pdfplumber import utils
from pdfplumber.utils import text as original
from pdfplumber.utils.text import TextMap, WordExtractor, WordMap

from . import _pdf
from ._stats import Stats

stats = Stats()
_left_alone: str | None = None  # why install() did nothing

_words = WordExtractor.extract_words
_wordmap = WordExtractor.extract_wordmap
_textmap = original.chars_to_textmap
_text = original.extract_text

_TEXTMAP_DEFAULTS = {
    name: p.default for name, p in inspect.signature(WordMap.to_textmap).parameters.items() if name != "self"
}

# Everything the native code stands in for. If someone has replaced any of it, their
# version has to run.
_STANDS_IN_FOR = [
    (WordExtractor, "get_char_dir"),
    (WordExtractor, "merge_chars"),
    (WordExtractor, "char_begins_new_word"),
    (WordExtractor, "iter_chars_to_words"),
    (WordExtractor, "iter_chars_to_lines"),
    (WordExtractor, "iter_extract_tuples"),
    (original, "WordExtractor"),
    (original, "cluster_objects"),
    (original, "objects_to_bbox"),
    (original, "get_line_cluster_key"),
    (original, "get_char_sort_key"),
]
_AND_FOR_TEXT = [
    (original, "WordMap"),
    (original, "TextMap"),
    (WordMap, "__init__"),
    (WordMap, "to_textmap"),
    (TextMap, "__init__"),
    (TextMap, "to_string"),
]
_METHODS = {name for owner, name in _STANDS_IN_FOR if owner is WordExtractor}


def _read(places):
    return [getattr(owner, name) for owner, name in places]


_words_code = _read(_STANDS_IN_FOR)
_text_code = _read(_AND_FOR_TEXT)


def _customised(extractor, for_text: bool) -> bool:
    if type(extractor) is not WordExtractor or not _METHODS.isdisjoint(vars(extractor)):
        return True
    if _read(_STANDS_IN_FOR) != _words_code:
        return True
    return for_text and (
        _read(_AND_FOR_TEXT) != _text_code
        or WordExtractor.extract_words is not _extract_words
        or WordExtractor.extract_wordmap is not _extract_wordmap
    )


def _native(call, extractor, *args, for_text: bool = False):
    """The native result in a tuple, or None if the original has to run."""
    if _customised(extractor, for_text):
        reason = "customised word extractor"
    else:
        try:
            result = call(extractor, *args)
            stats.fast += 1
            return (result,)
        except Exception as e:
            reason = e
    stats.handed_over(reason)
    return None


@functools.wraps(_words)
def _extract_words(self, chars, return_chars=False):
    result = _native(_pdf.word_tuples, self, chars) if type(chars) is list else None
    if result is None:
        return _words(self, chars, return_chars)
    if return_chars:
        return [{**word, "chars": word_chars} for word, word_chars in result[0]]
    return [word for word, _ in result[0]]


@functools.wraps(_wordmap)
def _extract_wordmap(self, chars):
    result = _native(_pdf.word_tuples, self, chars) if type(chars) is list else None
    return _wordmap(self, chars) if result is None else original.WordMap(result[0])


def _settle(textmap):
    """Turn a _LazyTextMap that has its pairs into a plain TextMap."""
    vars(textmap).pop("_pending", None)
    textmap.__class__ = TextMap


class _LazyTextMap(TextMap):
    """A TextMap that makes its (letter, character) pairs when they are first needed.

    extract_text() only wants the string, and one tuple per letter costs more than
    everything else. Once the pairs exist, the object turns into a plain TextMap.
    """

    def __getattr__(self, name):
        # Python calls this only for attributes that are not there
        if name == "tuples":
            pending = vars(self).get("_pending")
            if pending is not None:
                vars(self).setdefault("tuples", _pdf.text_pairs(*pending))
                _settle(self)
            return vars(self)["tuples"]
        raise AttributeError(f"{TextMap.__name__!r} object has no attribute {name!r}")

    def __reduce_ex__(self, protocol):  # for copy and pickle
        self.tuples  # noqa: B018
        _settle(self)
        return TextMap.__reduce_ex__(self, protocol)


def _extractor(kwargs):
    """The extractor the original would make, or None where making it logs a warning.

    The original then makes its own, and the warning must not appear twice.
    """
    if kwargs.get("vertical_ttb") is False or kwargs.get("horizontal_ltr") is False:
        return None
    return original.WordExtractor(**{k: kwargs[k] for k in original.WORD_EXTRACTOR_KWARGS if k in kwargs})


@functools.wraps(_textmap)
def _chars_to_textmap(chars, **kwargs):
    if type(chars) is not list or not chars:
        return _textmap(chars, **kwargs)
    # In this order, so that the same mistake is reported if there are several
    bbox = kwargs.get("layout_bbox") or original.objects_to_bbox(chars)
    extractor = _extractor(kwargs)
    if extractor is None:
        return _textmap(chars, **kwargs)
    options = {k: kwargs.get(k, default) for k, default in _TEXTMAP_DEFAULTS.items()}
    options["layout_bbox"] = bbox
    options["expansions"] = original.LIGATURES if options["expand_ligatures"] else {}
    result = _native(_pdf.textmap, extractor, chars, options, for_text=True)
    if result is None:
        return _textmap(chars, **kwargs)
    line_dir = options["line_dir_render"] or options["line_dir"]
    char_dir = options["char_dir_render"] or options["char_dir"]
    if result[0] is None or (line_dir, char_dir) != ("ttb", "ltr"):
        pairs = [] if result[0] is None else _pdf.text_pairs(*result[0])
        return TextMap(pairs, line_dir_render=line_dir, char_dir_render=char_dir)
    textmap = _LazyTextMap.__new__(_LazyTextMap)
    textmap.line_dir_render = line_dir
    textmap.char_dir_render = char_dir
    textmap.as_string = result[0][0]
    textmap._pending = result[0]
    return textmap


@functools.wraps(_text)
def _extract_text(chars, line_dir_render=None, char_dir_render=None, **kwargs):
    if type(chars) is list and chars and not kwargs.get("layout") and (extractor := _extractor(kwargs)) is not None:
        line_dir = line_dir_render or extractor.line_dir
        char_dir = char_dir_render or extractor.char_dir
        if (line_dir, char_dir) == ("ttb", "ltr"):
            tolerance = kwargs.get("y_tolerance", original.DEFAULT_Y_TOLERANCE)
            result = _native(_pdf.plain_text, extractor, chars, tolerance, for_text=True)
            if result is not None:
                return result[0]
    return _text(chars, line_dir_render, char_dir_render, **kwargs)


_PATCHES = [
    (WordExtractor, "extract_words", _words, _extract_words),
    (WordExtractor, "extract_wordmap", _wordmap, _extract_wordmap),
    (original, "chars_to_textmap", _textmap, _chars_to_textmap),
    (utils, "chars_to_textmap", _textmap, _chars_to_textmap),
    (original, "extract_text", _text, _extract_text),
    (utils, "extract_text", _text, _extract_text),
]


def _is_pdfplumbers(f) -> bool:
    # A wrapper can copy the original's name, but not the globals it runs with
    if isinstance(f, type):
        return f in (WordExtractor, WordMap, TextMap)
    module = getattr(f, "__module__", None) or ""
    return module.startswith("pdfplumber.utils.") and getattr(f, "__globals__", None) is vars(sys.modules[module])


def install() -> None:
    """Turn on, unless another package has changed these functions. Pages are still read natively then."""
    global _left_alone
    in_place = all(getattr(owner, name) in (old, new) for owner, name, old, new in _PATCHES)
    functions = [old for _, _, old, _ in _PATCHES] + _words_code + _text_code
    if not in_place or not all(map(_is_pdfplumbers, functions)):
        _left_alone = "text functions already replaced by something else"
        return
    _left_alone = None
    for owner, name, _, new in _PATCHES:
        setattr(owner, name, new)


def as_dict() -> dict:
    return stats.as_dict() | ({"left alone": _left_alone} if _left_alone else {})


def uninstall() -> None:
    for owner, name, old, new in _PATCHES:
        if getattr(owner, name) is new:  # otherwise it is someone else's by now
            setattr(owner, name, old)
