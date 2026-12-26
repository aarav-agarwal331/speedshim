"""Every test here compares the engine with unmodified pdfplumber, not with stored answers."""

import io
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

import pdfplumber
import pytest
from hypothesis import HealthCheck, given, settings
from hypothesis import strategies as st
from pdfmaker import make_pdf
from pdfplumber import page as page_module

import speedshim
from speedshim import _pdfplumber
from speedshim._stats import Stats


@pytest.fixture(autouse=True)
def restore():
    yield
    speedshim.disable()


def exact(value) -> str:
    # repr tells 1 from 1.0 and shows every digit. Inline images are named after a
    # memory address by pdfminer itself, so that part can never match.
    return re.sub(r"0x[0-9a-f]+|(?<='name': ')\d{6,}", "", repr(value))


def both(pdf):
    """The page objects from the original and from the shim, and hand-over reasons."""
    results = []
    for fast in (False, True):
        speedshim.disable()
        if fast:
            assert speedshim.enable("pdfplumber", "pdfminer") == {"pdfplumber": "on", "pdfminer": "on"}
        before = _pdfplumber.stats.fallback.copy()
        pdf.seek(0)
        pages = []
        with pdfplumber.open(pdf) as doc:
            for page in doc.pages:
                try:
                    pages.append(exact(page.objects))
                except Exception as e:
                    pages.append(type(e).__name__)
        results.append(pages)
    return *results, _pdfplumber.stats.fallback - before


NATIVE = {
    "text without Tm keeps int coordinates": b"BT /F1 12 Tf 72 720 Td (Hello) Tj ET",
    "kerning, spacing and scaling": b"BT /F1 9.5 Tf 2 Tc 3 Tw 90 Tz 14 TL 1 0 0 1 50 500 Tm [(A B) -120.5 (C) 30 (D)] TJ T* (x) Tj (y) ' 1 2 (z) \" ET",
    "undefined characters": rb"BT /F2 10 Tf 10 10 Td ( !\001\377) Tj ET",
    "string escapes": rb"BT /F1 10 Tf (a\(b\)\\ \101\7 \q (nested) \n) Tj <48656C6C6F2> Tj ET",
    "rotated text": b"BT /F1 10 Tf 0 1 -1 0 300 300 Tm (up) Tj ET",
    "saved state": b"q 2 0 0 2 10 10 cm 0.5 g BT /F1 10 Tf (in) Tj ET Q BT /F1 10 Tf (out) Tj ET Q Q",
    "every paint operator": b" ".join(b"10 10 m 20 30 l 40 10 l %s" % op for op in b"S s f f* B B* b b* n F".split()),
    "rectangles and lines": b"1.5 w [3 2] 0 d 10 20 100 50 re S 0 0 m 100 0 l S 0 0 m 50 50 l h S",
    "curves": b"0 0 m 10 20 30 40 50 60 c 1 2 3 4 v 5 6 7 8 y f",
    "several subpaths": b"0 0 m 10 0 l 20 20 m 30 30 40 40 re 5 5 m B",
    "path that does not start with a move": b"0 0 10 10 re S 5 5 l S",
    "colours": b"1 0 0 rg 0 0 1 RG 0 0 5 5 re B 0 0 0 1 k 0 0 5 5 re f /DeviceRGB cs 0.1 0.2 0.3 sc 0 0 5 5 re f",
    "pattern colour": b"/Pattern cs /P0 scn 0 0 5 5 re f",
    "marked content": b"/Span << /MCID 7 /X [1 << /Y 2 >>] >> BDC BT /F1 9 Tf (a) Tj ET EMC BT /F1 9 Tf (b) Tj ET /P BMC 0 0 1 1 re f",
    "tag on an earlier object": b"0 0 5 5 re f /Late BMC 5 5 l S",
    "image": b"q 100 0 0 50 10 10 cm /Im1 Do Q /T BMC 1 1 l S",
    "inline image": b"q 10 0 0 10 5 5 cm BI /W 4 /H 4 /BPC 1 /CS /G /IM true ID \xff\x00EI\xaa\n EI Q 0 0 1 1 re f",
    "form": b"0.5 g /Fm1 Do /Fm1 Do /Missing Do BT /F1 9 Tf (after) Tj ET",
    "unknown operators keep operands": b"1 2 3 foo 0 0 10 10 re f",
    "missing operands": b"5 l 1 0 0 cm 0 0 9 9 re f",
    "numbers": b"BT /F1 +12. Tf -.5 0.1234567890123456789 Td - 5 .25 Td (n) Tj 1.2.3 0 Td (m) Tj ET",
    "negative zero": b"-0 -0.75 5 5 re f -0. 0 5 5 re f BT /F1 9 Tf 0 1 -1 -0 30 40 Tm (a) Tj ET",
    "comments and junk": b"% note (\n0 0 5 5 re % more\r f > ] >> \0 0 0 6 6 re f",
    "empty": b"",
}


@pytest.mark.parametrize("content", NATIVE.values(), ids=NATIVE.keys())
@pytest.mark.parametrize("page", [{}, {"rotate": 90}, {"mediabox": "10 20.5 600 800"}, {"rotate": 180}, {"rotate": 270}])
def test_same_objects_without_help(content, page):
    form = b"/In << /MCID 3 >> BDC BT /F2 8 Tf 1 1 Td ( !) Tj ET 0 0 9 9 re S"
    original, shimmed, handed_over = both(make_pdf(content, forms={"Fm1": form}, **page))
    assert shimmed == original
    assert not handed_over


HANDED_OVER = {
    "wrong operand type": b"BT /F1 12 Tf (x) Tc (hi) Tj ET",
    "undefined font": b"BT /Nope 12 Tf (hi) Tj ET",
    "huge integer": b"BT /F1 12 Tf 99999999999999999999 0 Td (hi) Tj ET",
    "string that never ends": b"BT /F1 12 Tf (hi) Tj (oops ET",
    "form that draws itself": b"/Fm1 Do",
    "operator with stray bytes": b"BT /F1 12 Tf\x95 (hi) Tj ET",
    "very deep nesting": b"[" * 100_000,
}


@pytest.mark.parametrize("content", HANDED_OVER.values(), ids=HANDED_OVER.keys())
def test_original_takes_over(content):
    original, shimmed, handed_over = both(make_pdf(content, forms={"Fm1": b"/F1 9 Tf (x) TJ"}))
    assert shimmed == original
    assert sum(handed_over.values()) == 1


number = st.one_of(st.integers(-999, 999), st.floats(-999, 999).map(lambda x: round(x, 4))).map(lambda n: b"%a" % n)
text = st.binary(max_size=6).map(lambda b: b"<" + b.hex().encode() + b">")
operand = st.one_of(number, number, number, text, st.sampled_from([b"/F1", b"/F2", b"/Im1", b"/Fm1", b"[(a) -3 (b)]", b"true", b"<< /MCID 1 >>"]))
_arity = {
    2: "m l Td TD Tf", 6: "cm Tm c", 4: "re v y K k", 3: "rg RG", 1: "w g G Tc Tw Tz TL Ts Tj TJ Do cs CS BMC '",
    0: "q Q h S s f f* B b n BT ET T* EMC sc SCN",
}


@st.composite
def operator(draw):
    count = draw(st.sampled_from(sorted(_arity)))
    name = draw(st.sampled_from(_arity[count].split()))
    if draw(st.integers(0, 15)) == 0:
        args = draw(st.lists(operand, max_size=6))  # nonsense operands
    elif name == "Tf":
        args = [draw(st.sampled_from([b"/F1", b"/F2"])), draw(number)]
    elif name in ("Tj", "'"):
        args = [draw(text)]
    elif name == "TJ":
        args = [b"[" + b" ".join(draw(st.lists(st.one_of(number, text), max_size=4))) + b"]"]
    elif name == "Do":
        args = [draw(st.sampled_from([b"/Im1", b"/Fm1"]))]
    elif name in ("cs", "CS", "BMC"):
        args = [draw(st.sampled_from([b"/DeviceRGB", b"/DeviceGray", b"/DeviceCMYK", b"/Pattern"]))]
    else:
        args = draw(st.lists(number, min_size=count, max_size=count))
    return b" ".join([*args, name.encode()])


@settings(max_examples=300, deadline=None, suppress_health_check=list(HealthCheck))
@given(st.lists(operator(), max_size=40), st.sampled_from([0, 90]))
def test_random_drawings(operators, rotate):
    content = b"BT /F1 10 Tf ET\n" + b"\n".join(operators)
    original, shimmed, _ = both(make_pdf(content, forms={"Fm1": b"BT /F1 9 Tf (f) Tj ET 0 0 4 4 re f"}, rotate=rotate))
    assert shimmed == original


@settings(max_examples=300, deadline=None, suppress_health_check=list(HealthCheck))
@given(st.lists(st.sampled_from([bytes([b]) for b in b"()<>[]{}/%#\\. +-\n\r\x000159aEIBD~\xff"] + [b"BI ", b" ID ", b" EI ", b" Tj ", b"/F "]), max_size=60))
def test_random_bytes(pieces):
    content = b"BT /F1 10 Tf (a) Tj ET 0 0 5 5 re f " + b"".join(pieces)
    original, shimmed, _ = both(make_pdf(content))
    assert shimmed == original


@pytest.mark.parametrize("ending", [b"", b"\n", b"\r", b"\r\n", b"\n\n", b"\r\n\n", b"\n\r\n", b"\r\r", b"\n\r", b"\n\n\n", b" \n"])
def test_inline_image_data_ending(ending):
    original, shimmed, handed_over = both(make_pdf(b"BI /W 1 /H 1 ID abc" + ending + b"EI Q"))
    assert "raw=" in original[0]
    assert shimmed == original
    assert not handed_over


def test_threads():
    pdfs = [make_pdf(*[c for c in NATIVE.values()], forms={"Fm1": b"0 0 9 9 re S"}).getvalue() for _ in range(8)]

    def read(data):
        with pdfplumber.open(io.BytesIO(data)) as doc:
            return [exact(page.objects) for page in doc.pages]

    expected = read(pdfs[0])
    speedshim.enable("pdfplumber", "pdfminer")
    interval = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
        with ThreadPoolExecutor(8) as pool:
            assert all(result == expected for result in pool.map(read, pdfs * 5))
    finally:
        sys.setswitchinterval(interval)


def test_layout_parameters_use_the_original():
    speedshim.enable("pdfplumber")
    with pdfplumber.open(make_pdf(NATIVE["colours"]), laparams={}) as doc:
        assert doc.pages[0].rects
    assert _pdfplumber.stats.fallback["laparams set"]


def test_disable_restores_everything():
    from pdfminer import pdfinterp
    from pdfminer.psparser import PSBaseParser
    from pdfplumber.page import Page

    def current():
        return Page.parse_objects, pdfinterp.PDFContentParser, PSBaseParser.nexttoken

    before = current()
    speedshim.enable()
    assert all(a is not b for a, b in zip(before, current()))
    speedshim.disable()
    assert current() == before


def test_untested_version_is_left_alone(monkeypatch):
    monkeypatch.setattr(pdfplumber, "__version__", "99.0")
    assert "99.0" in speedshim.enable("pdfplumber")["pdfplumber"]
    assert _pdfplumber.Page.parse_objects is _pdfplumber._original


def test_version_with_other_internals_is_left_alone():
    # The shims must not even be imported then: what they look for may not be there
    code = """
import pdfplumber, pdfplumber.utils.text as text, speedshim
pdfplumber.__version__ = "0.10.4"
del text.WordExtractor.get_char_dir
result = speedshim.enable()
assert "0.10.4" in result["pdfplumber"] and result["yaml"] == "on", result
assert speedshim.status()["pdfplumber"] == {"fast": 0, "fallback": {}}
speedshim.disable()
"""
    subprocess.run([sys.executable, "-c", code], check=True)


def add_attribute(monkeypatch):
    monkeypatch.setattr(page_module, "ALL_ATTRS", page_module.ALL_ATTRS | {"_text"})


def replace_method(monkeypatch):
    old = page_module.Page.process_object
    monkeypatch.setattr(page_module.Page, "process_object", lambda self, obj: {**old(self, obj), "extra": 1})


def replace_drawing(monkeypatch):
    monkeypatch.setattr(page_module.PDFPageAggregatorWithMarkedContent, "render_char", lambda *args, **kwargs: 5.0)


@pytest.mark.parametrize("change", [add_attribute, replace_method, replace_drawing])
def test_replaced_page_reading_still_runs(change, monkeypatch):
    plain, _, _ = both(make_pdf(NATIVE["marked content"]))
    change(monkeypatch)
    original, shimmed, handed_over = both(make_pdf(NATIVE["marked content"]))
    assert shimmed == original != plain
    assert handed_over == {"customised page reading": 1}


def test_disable_keeps_a_replaced_method(monkeypatch):
    speedshim.enable("pdfplumber")
    monkeypatch.setattr(page_module.Page, "parse_objects", lambda self: {})
    speedshim.disable("pdfplumber")
    assert page_module.Page.parse_objects(None) == {}
    assert "already replaced" in speedshim.enable("pdfplumber")["pdfplumber"]


def test_normal_form_changed_between_pages():
    def read():
        with pdfplumber.open(make_pdf(b"BT /F1 9 Tf (\xae) Tj ET", b"BT /F1 9 Tf (\xae) Tj ET")) as doc:
            first = doc.pages[0].chars[0]["text"]
            doc.unicode_norm = "NFKC"
            return first, doc.pages[1].chars[0]["text"]

    assert read() == ("\ufb01", "fi")
    speedshim.enable()
    assert read() == ("\ufb01", "fi")


def test_reasons_do_not_pile_up():
    stats = Stats()
    for i in range(1000):
        stats.handed_over(ValueError(f"{i} " * 1000))
    assert len(stats.fallback) <= 201
    assert max(map(len, stats.fallback)) <= 100
    assert sum(stats.fallback.values()) == 1000


def test_unknown_name():
    with pytest.raises(ValueError, match="nope"):
        speedshim.enable("nope")
