"""Words and text: the native versions against pdfplumber's own, on made-up characters."""

import copy
import functools
import io
import logging
import pickle
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

import pdfplumber
import pytest
from hypothesis import HealthCheck, given, settings
from hypothesis import strategies as st
from pdfmaker import make_pdf
from pdfplumber import utils
from pdfplumber.utils import text as original

import speedshim
from speedshim import _pdfplumber_text


@pytest.fixture(autouse=True)
def restore():
    yield
    speedshim.disable()


def char(text, x0, top, width=5.0, height=10.0, **more):
    return {
        "text": text, "x0": x0, "x1": x0 + width, "top": top, "bottom": top + height, "doctop": top + 792,
        "upright": True, "height": height, "width": width, "size": height, "fontname": "F", **more,
    }  # fmt: skip


def line(text, x0=10.0, top=20.0, **more):
    return [char(c, x0 + 5 * i, top, **more) for i, c in enumerate(text)]


def outcome(function, chars, options):
    try:
        result = getattr(utils, function)(chars, **options)
    except Exception as e:
        return type(e).__name__, str(e)
    if isinstance(result, original.TextMap):
        pairs = [(letter, id(source)) for letter, source in result.tuples]
        return repr((result.as_string, result.line_dir_render, result.char_dir_render)), pairs
    return repr(result)


def both(function, chars, **options):
    """What the original and the shim return or raise, and hand-over reasons."""
    expected = outcome(function, chars, options)
    before = _pdfplumber_text.stats.fallback.copy()
    speedshim.enable("pdfplumber")
    got = outcome(function, chars, options)
    speedshim.disable()
    return expected, got, _pdfplumber_text.stats.fallback - before


FUNCTIONS = ["extract_words", "extract_text", "chars_to_textmap"]
DIRECTIONS = [(a, b) for a in ("ttb", "btt") for b in ("ltr", "rtl")]
DIRECTIONS += [(b, a) for a, b in DIRECTIONS]

PAGE = [
    *line("Two words, one line. "),
    *line("same line", 130.0, 21.5),
    *line("next (ﬁrst) ﬀ", 10, 40),  # ints as well as floats
    *line("up", 300.0, 20.0, upright=False),
    *line("late", 200.0, 20.0),
    char("", 50.0, 60.0),
    char("ab c", 55.0, 60.0, 20.0),
    char("\u00a0", 75.0, 60.0),
    char("\ud83d", 80.0, 60.0),  # half a surrogate pair, which broken fonts do produce
    char("😀", 85.0, 60.0),
]

OPTIONS = [
    {},
    {"x_tolerance": 0, "y_tolerance": 0},
    {"x_tolerance": 30.5, "y_tolerance": 25},
    {"x_tolerance": -1, "y_tolerance": -2.5},
    {"x_tolerance_ratio": 0.15, "y_tolerance_ratio": 1},
    {"keep_blank_chars": True},
    {"use_text_flow": True},
    {"split_at_punctuation": True, "expand_ligatures": False},
    {"split_at_punctuation": "ab c"},
    {"extra_attrs": ["fontname", "size"]},
    {"extra_attrs": ("text",)},
    *({"line_dir": a, "char_dir": b} for a, b in DIRECTIONS),
    {"line_dir_rotated": "btt", "char_dir_rotated": "rtl"},
    {"line_dir_render": "btt", "char_dir_render": "rtl"},
    {"line_dir_render": "ltr", "char_dir_render": "btt"},
]


@pytest.mark.parametrize("function", FUNCTIONS)
@pytest.mark.parametrize("options", OPTIONS, ids=str)
def test_same_result_without_help(function, options):
    if function == "extract_words":
        options = {k: v for k, v in options.items() if "render" not in k}
    expected, got, handed_over = both(function, PAGE, **options)
    assert got == expected
    assert not handed_over or (function == "extract_text" and options.get("extra_attrs") == ("text",))


def test_words_with_their_characters():
    expected, got, _ = both("extract_words", PAGE, return_chars=True, extra_attrs=["size"])
    assert got == expected


LAYOUTS = [
    {},
    {"layout_bbox": (0, 0, 612, 792), "layout_width": 612, "layout_height": 792},
    {"layout_bbox": (5, 5.5, 300, 200), "layout_width_chars": 60, "layout_height_chars": 9},
    {"layout_bbox": (0, 0, 9, 9), "x_density": 3, "y_density": 4.5, "x_shift": 2, "y_shift": -3.5},
    {"layout_width": 100, "layout_width_chars": 10},
    {"layout_width": -50, "layout_height": -50},
    {"layout_bbox": None},
    {"x_density": 0},
]


@pytest.mark.parametrize("options", LAYOUTS, ids=str)
@pytest.mark.parametrize("directions", DIRECTIONS)
@pytest.mark.parametrize("function", ["extract_text", "chars_to_textmap"])
def test_layout(function, directions, options):
    expected, got, _ = both(function, PAGE, layout=True, line_dir=directions[0], char_dir=directions[1], **options)
    assert got == expected


def without(key):
    return [{k: v for k, v in c.items() if k != key} for c in line("ab")]


UNUSUAL = {
    "no characters": ([], {}),
    "only blanks": (line("   "), {}),
    "no doctop": (without("doctop"), {}),
    "no height": (without("height"), {"char_dir": "btt", "line_dir": "ltr"}),
    "no size": (without("size"), {"x_tolerance_ratio": 0.1}),
    "no upright": (without("upright"), {}),
    "nan": (line("ab", float("nan")), {}),
    "infinity": (line("ab", float("inf")), {}),
    "huge integer": (line("ab", 2**60, width=5), {}),
    "text is None": ([char(None, 1.0, 1.0)], {}),
    "numbers as text": ([char("a", 1.0, 1.0) | {"x1": "9"}], {}),
    "missing attribute": (line("ab"), {"extra_attrs": ["nope"]}),
    "unknown direction": (line("ab"), {"line_dir": "up"}),
    "incompatible directions": (line("ab"), {"line_dir": "ltr", "char_dir": "rtl"}),
    "tolerance is None": (line("ab"), {"y_tolerance": None}),
    "short box": (line("ab"), {"layout_bbox": (1,)}),
    "tuple of characters": (tuple(line("ab")), {}),
    "negative zero": ([char("a", -0.0, 0), char("b", 0, -0.0)], {}),
}


@pytest.mark.parametrize("function", FUNCTIONS)
@pytest.mark.parametrize("case", UNUSUAL.values(), ids=UNUSUAL.keys())
def test_unusual_input(function, case):
    chars, options = case
    if function == "extract_words" and "layout_bbox" in options:
        pytest.skip("not an option of extract_words")
    expected, got, _ = both(function, chars, **options)
    assert got == expected


coordinate = st.one_of(st.integers(0, 40), st.floats(0, 40).map(lambda x: round(x, 2)))
characters = st.lists(
    st.builds(
        char,
        st.sampled_from([*"abc ,.(\n", "ﬁ", "", "xy", " a", "é", "字", "😀"]),
        coordinate,
        coordinate,
        st.sampled_from([0, 3, 5.0, 7.25]),
        st.sampled_from([0, 8, 10.0]),
        upright=st.sampled_from([True, True, True, False]),
        fontname=st.sampled_from("FG"),
    ),
    max_size=25,
)
tolerance = st.sampled_from([0, 1, 3, 3.5, 12.0])
common = {
    "x_tolerance": tolerance,
    "y_tolerance": tolerance,
    "x_tolerance_ratio": st.sampled_from([None, 0.2, 1]),
    "y_tolerance_ratio": st.sampled_from([None, 0.2, 1]),
    "keep_blank_chars": st.booleans(),
    "use_text_flow": st.booleans(),
    "extra_attrs": st.sampled_from([None, ["fontname"], ["fontname", "size"]]),
    "split_at_punctuation": st.sampled_from([False, True, "a,"]),
    "expand_ligatures": st.booleans(),
}
for_text = {
    "layout": st.booleans(),
    "layout_bbox": st.sampled_from([None, (0, 0, 40, 40), (3.5, 1, 20, 20)]),
    "layout_width": st.sampled_from([0, 40, 55.5]),
    "layout_height": st.sampled_from([0, 40, 55.5]),
    "x_density": st.sampled_from([1, 2.5, 7.25]),
    "y_density": st.sampled_from([1, 2.5, 13]),
}


def options(allowed):
    chosen = st.fixed_dictionaries({}, optional=allowed)
    return st.builds(lambda o, d: o | {"line_dir": d[0], "char_dir": d[1]}, chosen, st.sampled_from(DIRECTIONS))


relaxed = settings(max_examples=400, deadline=None, suppress_health_check=list(HealthCheck))


@relaxed
@given(characters, options(common), st.booleans())
def test_random_words(chars, chosen, return_chars):
    expected, got, _ = both("extract_words", chars, return_chars=return_chars, **chosen)
    assert got == expected


@relaxed
@given(st.sampled_from(["extract_text", "chars_to_textmap"]), characters, options(common | for_text))
def test_random_text(function, chars, chosen):
    expected, got, _ = both(function, chars, **chosen)
    assert got == expected


def test_page_methods():
    content = b"BT /F1 12 Tf 14 TL 72 700 Td (First line here) Tj T* (second \\(line\\)) Tj ET 70 680 200 40 re S"

    def read():
        with pdfplumber.open(make_pdf(content)) as doc:
            page = doc.pages[0]
            return repr([
                page.extract_text(), page.extract_text(layout=True), page.extract_words(), page.extract_text_lines(),
                page.search("line"), page.extract_tables(), page.crop((60, 60, 120, 120)).extract_text(),
            ])  # fmt: skip

    expected = read()
    speedshim.enable()
    before = _pdfplumber_text.stats.fast
    assert "second (line)" in expected
    assert read() == expected
    assert _pdfplumber_text.stats.fast > before


def test_arguments_are_not_changed():
    chars, chosen = line("ab c"), {"extra_attrs": ["size"], "layout": True}
    copies = repr(chars), repr(chosen)
    speedshim.enable("pdfplumber")
    utils.extract_text(chars, **chosen)
    assert (repr(chars), repr(chosen)) == copies


def shouting(function):
    @functools.wraps(function)
    def wrapper(self, *args):
        for word, chars in function(self, *args):
            yield {**word, "text": word["text"].upper()}, chars

    return wrapper


def test_replaced_code_still_runs(monkeypatch):
    class Shouting(original.TextMap):
        def to_string(self):
            return super().to_string().upper()

    speedshim.enable("pdfplumber")
    with monkeypatch.context() as patch:
        patch.setattr(original.WordExtractor, "iter_extract_tuples", shouting(original.WordExtractor.iter_extract_tuples))
        assert utils.extract_text(line("ab")) == "AB"
        assert utils.extract_words(line("ab"))[0]["text"] == "AB"
    with monkeypatch.context() as patch:
        patch.setattr(original, "TextMap", Shouting)
        assert utils.extract_text(line("ab")) == "AB"
    with monkeypatch.context() as patch:
        patch.setattr(original, "cluster_objects", lambda xs, *args, **kwargs: [[x] for x in xs])
        assert utils.extract_text(line("ab")) == "a\nb"
    with monkeypatch.context() as patch:
        patch.setattr(original.WordExtractor, "char_begins_new_word", lambda *args, **kwargs: True)
        assert utils.extract_text(line("ab")) == "a b"
    assert utils.extract_text(line("ab")) == "ab"


def test_disable_keeps_other_peoples_changes(monkeypatch):
    def mine(chars, **kwargs):
        return "mine"

    speedshim.enable("pdfplumber")
    monkeypatch.setattr(utils, "extract_text", mine)
    speedshim.disable("pdfplumber")
    assert utils.extract_text is mine
    assert original.extract_text is _pdfplumber_text._text
    speedshim.enable("pdfplumber")
    assert utils.extract_text is mine
    assert "left alone" in speedshim.status()["pdfplumber"]["text"]


def test_deprecation_warning_appears_once(caplog):
    speedshim.enable("pdfplumber")
    with caplog.at_level(logging.WARNING):
        utils.extract_text(line("ab"), vertical_ttb=False, line_dir_render="btt")
    assert len(caplog.records) == 1


def test_values_changed_while_reading():
    class Meddler:
        """A key that lands where "x1" is looked up, and replaces the text from there."""

        def __init__(self, owner):
            self.owner = owner

        def __hash__(self):
            return hash("x1")

        def __eq__(self, other):
            self.owner["text"] = "".join(["re", "placed"])
            return False

    chars = []
    for i in range(50):
        c = {"text": "".join(["a", str(i)])}
        c[Meddler(c)] = 1
        c.update({k: v for k, v in char("", 5.0 * i, 1.0).items() if k != "text"})
        chars.append(c)
    speedshim.enable("pdfplumber")
    assert isinstance(utils.extract_text(chars), str)


def test_threads():
    data = make_pdf(*[b"BT /F1 9 Tf 12 TL 50 700 Td (Page %d) Tj T* (more text) Tj ET" % i for i in range(20)]).getvalue()

    def read(_):
        with pdfplumber.open(io.BytesIO(data)) as doc:
            return [(page.extract_text(layout=True), repr(page.extract_words())) for page in doc.pages]

    expected = read(None)
    speedshim.enable()
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
        with ThreadPoolExecutor(8) as pool:
            assert all(result == expected for result in pool.map(read, range(24)))
    finally:
        sys.setswitchinterval(interval)


def test_text_map_can_be_copied_and_pickled():
    chars = line("a ﬁ b")
    plain = utils.chars_to_textmap(chars, layout=True)
    speedshim.enable("pdfplumber")
    for remake in (copy.copy, copy.deepcopy, lambda t: pickle.loads(pickle.dumps(t))):
        textmap = utils.chars_to_textmap(chars, layout=True)
        assert isinstance(textmap, original.TextMap)
        assert not hasattr(textmap, "nope")
        again = remake(textmap)
        assert type(again) is type(textmap) is original.TextMap
        assert vars(again).keys() == vars(plain).keys()
        assert repr(again.tuples) == repr(textmap.tuples) == repr(plain.tuples)


def test_text_map_keeps_the_text_it_was_made_from():
    chars = line("abc")
    speedshim.enable("pdfplumber")
    textmap = utils.chars_to_textmap(chars)
    chars[0]["text"] = "X"
    del chars[1:]
    assert [letter for letter, _ in textmap.tuples] == ["a", "b", "c"]
    assert textmap.tuples[0][1] is chars[0]


def test_text_map_with_replaced_pairs_can_be_copied():
    speedshim.enable("pdfplumber")
    textmap = utils.chars_to_textmap(line("abc"))
    textmap.tuples = [("z", None)]
    for again in (copy.copy(textmap), copy.deepcopy(textmap), pickle.loads(pickle.dumps(textmap))):
        assert again.tuples == [("z", None)]


def test_very_long_text_goes_to_the_original():
    chars = [char("x" * 1_000_000, 5.0 * i, 1.0) for i in range(6)]
    for function in ("extract_words", "extract_text"):
        expected, got, handed_over = both(function, chars)
        assert got == expected
        assert set(handed_over) == {"very long text"}


def test_helper_replaced_by_something_that_is_not_a_function():
    code = """
import functools, speedshim
from pdfplumber import utils
utils.text.cluster_objects = functools.partial(utils.text.cluster_objects)
assert speedshim.enable("pdfplumber") == {"pdfplumber": "on"}
assert "left alone" in speedshim.status()["pdfplumber"]["text"]
"""
    subprocess.run([sys.executable, "-c", code], check=True)
