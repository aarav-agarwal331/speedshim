import io

import pytest
import yaml
from hypothesis import given, settings
from hypothesis import strategies as st

import speedshim
from speedshim._yaml import _original, safe_load, safe_load_all

pytestmark = pytest.mark.skipif(not yaml.__with_libyaml__, reason="needs libyaml")


def outcome(function, *args):
    try:
        result = function(*args)
        return repr(list(result) if hasattr(result, "__next__") else result)
    except Exception as e:
        return type(e).__name__, str(e)


def assert_same(text):
    assert outcome(safe_load, text) == outcome(_original[0], text)
    assert outcome(safe_load_all, text) == outcome(_original[1], text)


@pytest.mark.parametrize(
    "text",
    ["", "a: 1", "- 1\n- [2, {x: null}]", "a: 1\n---\nb: 2", "a: [", "a\t: 1", "\ufeffa", "!!str 1", "!x 1", "x: |#\n  a",
     "[a?b]", "? a\n: b", "d: 2026-12-21", "a: &x 1\nb: *x", "%YAML 1.1\n---\na", "a: !!python/none x", b"a: caf\xc3\xa9", b"\xff"],
)
def test_same_result_or_same_error(text):
    assert_same(text)


@settings(max_examples=500, deadline=None)
@given(st.text(alphabet="ab1:-?!|>#&*[]{},'\"%@ \n\t.~", max_size=25))
def test_random_text(text):
    assert_same(text)


def test_error_names_the_file(tmp_path):
    path = tmp_path / "bad.yaml"
    path.write_text("a: [")
    with open(path) as f, pytest.raises(yaml.YAMLError, match="bad.yaml"):
        safe_load(f)


def test_reads_streams():
    assert safe_load(io.BytesIO(b"a: 1")) == {"a": 1}
    assert safe_load(io.StringIO("a: !!int '1'")) == {"a": 1}


def test_tags_registered_on_safe_loader(monkeypatch):
    monkeypatch.setattr(yaml.SafeLoader, "yaml_constructors", dict(yaml.SafeLoader.yaml_constructors))
    yaml.SafeLoader.add_constructor("!x", lambda loader, node: "custom")
    assert safe_load("!x 1") == "custom"


def test_switching():
    speedshim.enable("yaml")
    assert yaml.safe_load is safe_load
    speedshim.disable("yaml")
    assert yaml.safe_load is _original[0]
