// Words and text. Groups the characters of a page into lines and words, and builds
// what pdfplumber.utils.text would: word dictionaries, a page's text map, or a string.
//
// The input is any list of character dictionaries, so cropped and filtered pages work
// too. As in the page engine, anything rare throws Bail and the original code runs.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "python.hpp"

using namespace speedshim;

namespace {

struct Keys {
#define KEYS(X) X(text) X(x0) X(x1) X(top) X(doctop) X(bottom) X(upright) X(height) X(width) X(direction) X(size)
#define X(k) PyObject* k = PyUnicode_InternFromString(#k);
    KEYS(X)
#undef X
};
Keys* K;

py::object own(PyObject* o) {
    if (!o) throw py::error_already_set();
    return py::reinterpret_steal<py::object>(o);
}

void put(PyObject* dict, PyObject* key, PyObject* value) {
    if (PyDict_SetItem(dict, key, value) < 0) throw py::error_already_set();
}

PyObject* get(PyObject* dict, PyObject* key) {
    PyObject* v = PyDict_GetItemWithError(dict, key);  // borrowed
    if (!v) {
        if (PyErr_Occurred()) throw py::error_already_set();
        throw Bail{"character without the usual keys"};
    }
    return v;
}

Num finite_or_inf(PyObject* o) {
    Num n = to_num(o);
    if (std::isnan(n.v)) throw Bail{"not a number"};  // sorting would depend on the algorithm
    return n;
}

Num number(PyObject* dict, PyObject* key) { return finite_or_inf(get(dict, key)); }

// ---- Directions -------------------------------------------------------------------

enum Dir { ttb, btt, ltr, rtl };

Dir to_dir(py::handle h) {
    static const char* names[] = {"ttb", "btt", "ltr", "rtl"};
    if (PyUnicode_CheckExact(h.ptr()))
        for (int d = 0; d < 4; d++)
            if (PyUnicode_CompareWithASCIIString(h.ptr(), names[d]) == 0) return (Dir)d;
    throw Bail{"unknown direction"};
}

struct Box {
    Num x0, top, x1, bottom;

    // POSITION_KEYS: the side that comes first when reading in this direction
    Num side(Dir d) const { return d == ttb ? top : d == btt ? bottom : d == ltr ? x0 : x1; }
    // get_line_cluster_key: the same, negated where reading runs backwards
    double key(Dir d) const { return d == btt || d == rtl ? -side(d).v : side(d).v; }
};

// ---- Clustering -------------------------------------------------------------------

// pdfplumber.utils.cluster_objects. Sorts the distinct values, starts a new cluster at
// each gap wider than the tolerance, and returns the items of each cluster in their
// original order. With preserve_order, items stay in place and a cluster is instead
// cut wherever the next item belongs to a different one.
std::vector<std::vector<int>> cluster(const std::vector<double>& values, Num tolerance, bool preserve_order) {
    const int n = (int)values.size();
    std::vector<int> by_value(n), id(n);
    for (int i = 0; i < n; i++) by_value[i] = i;
    if (!std::is_sorted(values.begin(), values.end()))
        std::sort(by_value.begin(), by_value.end(), [&](int a, int b) { return values[a] < values[b]; });
    int count = 0;
    for (int i = 0; i < n; i++) {
        double x = values[by_value[i]];
        if (i == 0) count = 1;
        else {
            double last = values[by_value[i - 1]];
            if (x != last && (tolerance.v == 0 || !(x <= last + tolerance.v))) count++;
        }
        id[by_value[i]] = count - 1;
    }
    std::vector<std::vector<int>> out;
    if (preserve_order) {
        for (int i = 0; i < n; i++) {
            if (i == 0 || id[i] != id[i - 1]) out.emplace_back();
            out.back().push_back(i);
        }
    } else {
        out.resize(count);
        for (int i = 0; i < n; i++) out[id[i]].push_back(i);
    }
    return out;
}

// ---- Characters and words ---------------------------------------------------------

struct Char {
    PyObject* dict;  // kept alive by Words::list_
    // Owned: a lookup in a dictionary with unusual keys can run a user's __eq__,
    // which could replace a value that was read a moment earlier
    py::object text, x0, top, x1, bottom;
    Box box;
};

struct Word {
    size_t begin, end;  // range in Words::order
    PyObject *x0, *top, *x1, *bottom;  // owned by its characters
    Box box;
    Num doctop;
    Dir direction;
};

// The settings of a WordExtractor, read once per call.
struct Settings {
    Num x_tolerance, y_tolerance, x_ratio, y_ratio;
    bool has_x_ratio, has_y_ratio, keep_blank_chars, use_text_flow, vertical_ttb, horizontal_ltr;
    Dir line_dir, char_dir, line_dir_rotated, char_dir_rotated;
    std::vector<py::object> extra_attrs;
    py::object punctuation, expansions;
    bool expand_ascii = false;  // whether any ligature key is ASCII; pdfplumber's are not

    explicit Settings(py::handle ex) {
        auto flag = [&](const char* name) {
            int v = PyObject_IsTrue(ex.attr(name).ptr());
            if (v < 0) throw py::error_already_set();
            return v != 0;
        };
        auto num = [&](const char* name) { return finite_or_inf(py::object(ex.attr(name)).ptr()); };
        x_tolerance = num("x_tolerance");
        y_tolerance = num("y_tolerance");
        has_x_ratio = !ex.attr("x_tolerance_ratio").is_none();
        has_y_ratio = !ex.attr("y_tolerance_ratio").is_none();
        if (has_x_ratio) x_ratio = num("x_tolerance_ratio");
        if (has_y_ratio) y_ratio = num("y_tolerance_ratio");
        keep_blank_chars = flag("keep_blank_chars");
        use_text_flow = flag("use_text_flow");
        // The original tests these two with `not`, so any false value counts
        vertical_ttb = flag("vertical_ttb");
        horizontal_ltr = flag("horizontal_ltr");
        line_dir = to_dir(ex.attr("line_dir"));
        char_dir = to_dir(ex.attr("char_dir"));
        line_dir_rotated = to_dir(ex.attr("line_dir_rotated"));
        char_dir_rotated = to_dir(ex.attr("char_dir_rotated"));
        py::object attrs = ex.attr("extra_attrs");
        if (!PyList_CheckExact(attrs.ptr()) && !PyTuple_CheckExact(attrs.ptr())) throw Bail{"odd extra_attrs"};
        for (py::handle a : attrs) {
            if (!PyUnicode_CheckExact(a.ptr())) throw Bail{"odd extra_attrs"};
            extra_attrs.push_back(py::reinterpret_borrow<py::object>(a));
        }
        punctuation = ex.attr("split_at_punctuation");
        if (!PyUnicode_CheckExact(punctuation.ptr())) throw Bail{"odd split_at_punctuation"};
        expansions = ex.attr("expansions");
        check_expansions();
    }

    void check_expansions() {
        if (!PyDict_CheckExact(expansions.ptr())) throw Bail{"odd ligatures"};
        PyObject *k, *v;
        for (Py_ssize_t pos = 0; PyDict_Next(expansions.ptr(), &pos, &k, &v);) {
            if (!PyUnicode_CheckExact(k) || !PyUnicode_CheckExact(v)) throw Bail{"odd ligatures"};
            expand_ascii |= (bool)PyUnicode_IS_ASCII(k);
        }
    }

    // expansions.get(text, text)
    PyObject* expand(PyObject* text) const {
        if (PyUnicode_IS_ASCII(text) && !expand_ascii) return text;
        PyObject* v = PyDict_GetItemWithError(expansions.ptr(), text);
        if (!v && PyErr_Occurred()) throw py::error_already_set();
        if (v && !PyUnicode_CheckExact(v)) throw Bail{"odd ligatures"};  // changed since check_expansions
        return v ? v : text;
    }

    Dir char_direction(bool upright) const {
        if (!upright && !vertical_ttb) return btt;
        if (upright && !horizontal_ltr) return rtl;
        return upright ? char_dir : char_dir_rotated;
    }
};

bool is_space(PyObject* s) {
    Py_ssize_t n = PyUnicode_GET_LENGTH(s);
    for (Py_ssize_t i = 0; i < n; i++)
        if (!Py_UNICODE_ISSPACE(PyUnicode_READ_CHAR(s, i))) return false;
    return n > 0;
}

using Text = std::vector<Py_UCS4>;

void append(Text& out, PyObject* s) {
    Py_ssize_t n = PyUnicode_GET_LENGTH(s);
    // One character can stand for a very long text in a PDF made to use up memory. Four
    // bytes per letter would then cost more than the original does.
    if ((size_t)n + out.size() > 5'000'000) throw Bail{"very long text"};
    for (Py_ssize_t i = 0; i < n; i++) out.push_back(PyUnicode_READ_CHAR(s, i));
}

py::object to_str(const Text& t) {
    return own(PyUnicode_FromKindAndData(PyUnicode_4BYTE_KIND, t.data(), (Py_ssize_t)t.size()));
}

// WordExtractor.iter_extract_tuples
class Words {
public:
    Words(py::handle extractor, py::handle input) : set(extractor) {
        if (!PyList_CheckExact(input.ptr())) throw Bail{"characters are not in a list"};
        list_ = own(PySequence_List(input.ptr()));  // keeps every dictionary alive
        size_t n = (size_t)PyList_GET_SIZE(list_.ptr());
        if (n > 100'000'000) throw Bail{"too many characters"};
        std::vector<size_t> starts = group_starts(n);
        chars.reserve(n);
        for (size_t i = 0; i < n; i++) chars.push_back(load(PyList_GET_ITEM(list_.ptr(), (Py_ssize_t)i)));
        order.reserve(n);
        for (size_t g = 0; g < starts.size(); g++)
            group(starts[g], g + 1 < starts.size() ? starts[g + 1] : n);
    }

    std::vector<Char> chars;
    std::vector<int> order;  // indexes into chars, word after word
    std::vector<Word> words;
    Settings set;

    const py::object& list() const { return list_; }

    void append_text(Text& out, const Word& w) const {
        for (size_t i = w.begin; i < w.end; i++) append(out, set.expand(chars[order[i]].text.ptr()));
    }

private:
    py::object list_;

    static bool upright(PyObject* dict) {
        PyObject* u = get(dict, K->upright);
        if (u != Py_True && u != Py_False) throw Bail{"odd upright value"};
        return u == Py_True;
    }

    static Char load(PyObject* d) {
        auto value = [d](PyObject* key) { return py::reinterpret_borrow<py::object>(get(d, key)); };
        Char c{d, value(K->text), value(K->x0), value(K->top), value(K->x1), value(K->bottom), {}};
        if (!PyUnicode_CheckExact(c.text.ptr())) throw Bail{"character without text"};
#if PY_VERSION_HEX < 0x030C0000
        if (PyUnicode_READY(c.text.ptr()) < 0) throw py::error_already_set();
#endif
        c.box = {finite_or_inf(c.x0.ptr()), finite_or_inf(c.top.ptr()), finite_or_inf(c.x1.ptr()),
                 finite_or_inf(c.bottom.ptr())};
        return c;
    }

    // itertools.groupby on (upright, *extra_attrs): where each run of equal keys starts
    std::vector<size_t> group_starts(size_t n) const {
        std::vector<size_t> starts;
        std::vector<py::object> first, mine(set.extra_attrs.size());
        bool first_up = false;
        for (size_t i = 0; i < n; i++) {
            PyObject* d = PyList_GET_ITEM(list_.ptr(), (Py_ssize_t)i);
            if (!PyDict_CheckExact(d)) throw Bail{"character is not a plain dictionary"};
            bool up = upright(d), same = i > 0 && up == first_up;
            for (size_t k = 0; k < mine.size(); k++)
                mine[k] = py::reinterpret_borrow<py::object>(get(d, set.extra_attrs[k].ptr()));
            for (size_t k = 0; same && k < mine.size(); k++) {
                int eq = PyObject_RichCompareBool(first[k].ptr(), mine[k].ptr(), Py_EQ);
                if (eq < 0) throw py::error_already_set();
                same = eq != 0;
            }
            if (!same) {
                starts.push_back(i);
                first = mine;
                first_up = up;
            }
        }
        return starts;
    }

    void group(size_t begin, size_t end) {
        std::vector<int> line;
        if (set.use_text_flow) {
            for (size_t i = begin; i < end; i++) line.push_back((int)i);
            split(line, set.char_dir);
            return;
        }
        // iter_chars_to_lines
        bool up = upright(chars[begin].dict);
        Dir line_dir = up ? set.line_dir : set.line_dir_rotated, char_dir = set.char_direction(up);
        std::vector<double> keys;
        keys.reserve(end - begin);
        for (size_t i = begin; i < end; i++) keys.push_back(chars[i].box.key(line_dir));
        Num tolerance = line_dir == ttb || line_dir == btt ? set.y_tolerance : set.x_tolerance;
        for (auto& members : cluster(keys, tolerance, false)) {
            line.clear();
            for (int m : members) line.push_back((int)begin + m);
            sort_line(line, char_dir);
            split(line, char_dir);
        }
    }

    // sorted(line, key=get_char_sort_key(direction))
    void sort_line(std::vector<int>& line, Dir d) const {
        struct Item {
            double a, b;
            int index;
        };
        std::vector<Item> items;
        items.reserve(line.size());
        for (int i : line) {
            const Box& b = chars[i].box;
            switch (d) {
                case ltr: items.push_back({b.x0.v, b.x0.v, i}); break;
                case rtl: items.push_back({-b.x1.v, -b.x0.v, i}); break;
                case ttb: items.push_back({b.top.v, b.bottom.v, i}); break;
                case btt: {
                    Num sum = b.top + number(chars[i].dict, K->height);
                    if (std::isnan(sum.v)) throw Bail{"not a number"};
                    items.push_back({-sum.v, -b.top.v, i});
                }
            }
        }
        auto before = [](const Item& p, const Item& q) { return p.a < q.a || (p.a == q.a && p.b < q.b); };
        if (std::is_sorted(items.begin(), items.end(), before)) return;
        std::stable_sort(items.begin(), items.end(), before);
        for (size_t i = 0; i < line.size(); i++) line[i] = items[i].index;
    }

    // iter_chars_to_words
    void split(const std::vector<int>& line, Dir direction) {
        size_t start = order.size();
        auto finish = [&] {
            if (order.size() > start) merge(start, order.size());
            start = order.size();
        };
        const bool no_punctuation = PyUnicode_GET_LENGTH(set.punctuation.ptr()) == 0;
        for (int i : line) {
            const Char& c = chars[i];
            if (!set.keep_blank_chars && is_space(c.text.ptr())) {
                finish();
                continue;
            }
            // `text in punctuation` is a substring test, so it is true for empty text
            bool alone = no_punctuation ? PyUnicode_GET_LENGTH(c.text.ptr()) == 0 : contains(c.text.ptr());
            if (alone) {
                finish();
                order.push_back(i);
                finish();
                continue;
            }
            if (order.size() > start && begins_word(chars[order.back()], c, direction)) finish();
            order.push_back(i);
        }
        finish();
    }

    bool contains(PyObject* text) const {
        int r = PyUnicode_Contains(set.punctuation.ptr(), text);
        if (r < 0) throw py::error_already_set();
        return r != 0;
    }

    // char_begins_new_word
    bool begins_word(const Char& prev, const Char& cur, Dir d) const {
        Num xt = set.has_x_ratio ? set.x_ratio * number(prev.dict, K->size) : set.x_tolerance;
        Num yt = set.has_y_ratio ? set.y_ratio * number(prev.dict, K->size) : set.y_tolerance;
        const Box &p = prev.box, &c = cur.box;
        Num x, y, ay, cy, ax, bx, cx;
        if (d == ltr || d == rtl) {
            x = xt, y = yt, ay = p.top, cy = c.top;
            if (d == ltr) ax = p.x0, bx = p.x1, cx = c.x0;
            else ax = -p.x1, bx = -p.x0, cx = -c.x1;
        } else {
            x = yt, y = xt, ay = p.x0, cy = c.x0;
            if (d == ttb) ax = p.top, bx = p.bottom, cx = c.top;
            else ax = -p.bottom, bx = -p.top, cx = -c.bottom;
        }
        return cx.v < ax.v || cx.v > (bx + x).v || std::fabs((cy - ay).v) > y.v;
    }

    // The bounding box in merge_chars. min() and max() return the first of equal
    // values, so the box points at the very number object Python would have picked.
    void merge(size_t begin, size_t end) {
        const Char& f = chars[order[begin]];
        Word w{begin,          end,   f.x0.ptr(), f.top.ptr(), f.x1.ptr(),
               f.bottom.ptr(), f.box, {},         set.char_direction(upright(f.dict))};
        for (size_t i = begin + 1; i < end; i++) {
            const Char& c = chars[order[i]];
            if (c.box.x0.v < w.box.x0.v) w.box.x0 = c.box.x0, w.x0 = c.x0.ptr();
            if (c.box.top.v < w.box.top.v) w.box.top = c.box.top, w.top = c.top.ptr();
            if (c.box.x1.v > w.box.x1.v) w.box.x1 = c.box.x1, w.x1 = c.x1.ptr();
            if (c.box.bottom.v > w.box.bottom.v) w.box.bottom = c.box.bottom, w.bottom = c.bottom.ptr();
        }
        w.doctop = w.box.top + (number(f.dict, K->doctop) - f.box.top);
        words.push_back(w);
    }
};

// ---- What Python asks for ---------------------------------------------------------

py::list char_dicts(const Words& ws, const Word& w) {
    py::object out = own(PyList_New((Py_ssize_t)(w.end - w.begin)));
    for (size_t i = w.begin; i < w.end; i++)
        PyList_SET_ITEM(out.ptr(), (Py_ssize_t)(i - w.begin), Py_NewRef(ws.chars[ws.order[i]].dict));
    return out;
}

// list(extractor.iter_extract_tuples(chars))
py::list word_tuples(py::handle extractor, py::handle input) {
    PauseGC pause;
    Words ws(extractor, input);
    // As in the engine, every word starts as a copy of one dictionary with all the keys
    py::dict blank;
    for (PyObject* key : {K->text, K->x0, K->x1, K->top, K->doctop, K->bottom, K->upright, K->height, K->width,
                          K->direction})
        put(blank.ptr(), key, Py_None);
    static PyObject* directions[] = {PyUnicode_InternFromString("ttb"), PyUnicode_InternFromString("btt"),
                                     PyUnicode_InternFromString("ltr"), PyUnicode_InternFromString("rtl")};
    py::object out = own(PyList_New((Py_ssize_t)ws.words.size()));
    Text text;
    for (size_t i = 0; i < ws.words.size(); i++) {
        const Word& w = ws.words[i];
        PyObject* first = ws.chars[ws.order[w.begin]].dict;
        py::object word = own(PyDict_Copy(blank.ptr()));
        text.clear();
        ws.append_text(text, w);
        put(word.ptr(), K->text, to_str(text).ptr());
        put(word.ptr(), K->x0, w.x0);
        put(word.ptr(), K->x1, w.x1);
        put(word.ptr(), K->top, w.top);
        put(word.ptr(), K->doctop, to_py(w.doctop).ptr());
        put(word.ptr(), K->bottom, w.bottom);
        put(word.ptr(), K->upright, get(first, K->upright));
        put(word.ptr(), K->height, to_py(w.box.bottom - w.box.top).ptr());
        put(word.ptr(), K->width, to_py(w.box.x1 - w.box.x0).ptr());
        put(word.ptr(), K->direction, directions[w.direction]);
        for (const py::object& key : ws.set.extra_attrs) put(word.ptr(), key.ptr(), get(first, key.ptr()));
        PyObject* pair = PyTuple_Pack(2, word.ptr(), char_dicts(ws, w).ptr());
        PyList_SET_ITEM(out.ptr(), (Py_ssize_t)i, own(pair).release().ptr());
    }
    return out;
}

// The string that utils.extract_text builds when layout is off
py::object plain_text(py::handle extractor, py::handle input, py::handle tolerance) {
    PauseGC pause;
    Words ws(extractor, input);
    // As an extra attribute, "text" replaces the word's text with its first character's
    for (const py::object& key : ws.set.extra_attrs)
        if (PyUnicode_Compare(key.ptr(), K->text) == 0) throw Bail{"odd extra_attrs"};
    std::vector<double> keys;
    for (const Word& w : ws.words) keys.push_back(w.box.key(ws.set.line_dir));
    Text out;
    bool first_line = true;
    for (auto& line : cluster(keys, finite_or_inf(tolerance.ptr()), false)) {
        if (!first_line) out.push_back('\n');
        first_line = false;
        for (size_t i = 0; i < line.size(); i++) {
            if (i) out.push_back(' ');
            ws.append_text(out, ws.words[line[i]]);
        }
    }
    return to_str(out);
}

// Python's round(): to the nearest integer, and to the even one from halfway
long long py_round(double x) {
    double r = std::nearbyint(x);
    if (!(std::fabs(r) <= 1e7)) throw Bail{"very large layout"};
    return (long long)r;
}

struct Layout {
    long long width_chars = 0, height_chars = 0;
    Num x_density, y_density, x_origin, y_origin;
};

// WordMap.to_textmap for words that are already in order. The original makes a list of
// (letter, character) pairs. This keeps the letters, and for each one the index of its
// character, or -1 for a blank or newline the layout added. See text_pairs.
class TextMapBuilder {
public:
    TextMapBuilder(const Words& ws, Dir line_dir, Dir char_dir, Num tolerance, const Layout* layout)
        : ws_(ws) {
        std::vector<double> keys;
        for (const Word& w : ws.words) keys.push_back(w.box.key(line_dir));
        long long newlines = 0;
        bool first_line = true;
        for (auto& line : cluster(keys, tolerance, true)) {
            long long want = 0;
            if (layout) want = distance(ws.words[line[0]].box, line_dir, layout->y_origin, layout->y_density);
            long long add = std::max<long long>(first_line ? 0 : 1, want - newlines);
            first_line = false;
            for (long long i = 0; i < add; i++) {
                if (layout && (text.empty() || text.back() == '\n')) blanks(layout->width_chars);
                push('\n', -1);
            }
            newlines += add;
            long long length = 0;
            for (int i : line) {
                const Word& w = ws.words[i];
                want = layout ? distance(w.box, char_dir, layout->x_origin, layout->x_density) : 0;
                long long spaces = std::max(std::min<long long>(1, length), want - length);
                blanks(spaces);
                length += spaces;
                length += letters(w);
            }
            if (layout) blanks(layout->width_chars - length);
        }
        if (layout) finish(*layout, newlines);
    }

    py::tuple result() const {
        py::bytes sources((const char*)sources_.data(), sources_.size() * sizeof(int));
        return py::make_tuple(to_str(text), ws_.list(), sources);
    }

private:
    const Words& ws_;
    Text text;
    std::vector<int> sources_;

    static long long distance(const Box& b, Dir d, Num origin, Num density) {
        Num raw = b.side(d) - origin;
        return py_round(raw.v * (d == btt || d == rtl ? -1 : 1) / density.v);
    }

    void push(Py_UCS4 letter, int source) {
        if (text.size() >= 50'000'000) throw Bail{"very large layout"};
        text.push_back(letter);
        sources_.push_back(source);
    }

    void blanks(long long n) {
        for (; n > 0; n--) push(' ', -1);
    }

    long long letters(const Word& w) {
        long long count = 0;
        for (size_t i = w.begin; i < w.end; i++) {
            PyObject* s = ws_.set.expand(ws_.chars[ws_.order[i]].text.ptr());
            Py_ssize_t n = PyUnicode_GET_LENGTH(s);
            for (Py_ssize_t k = 0; k < n; k++, count++) push(PyUnicode_READ_CHAR(s, k), ws_.order[i]);
        }
        return count;
    }

    void finish(const Layout& layout, long long newlines) {
        long long add = layout.height_chars - (newlines + 1);
        for (long long i = 0; i < add; i++) {
            if (i > 0) blanks(layout.width_chars);
            push('\n', -1);
        }
        if (text.empty()) throw Bail{"empty layout"};
        // Only a newline the layout added is dropped, not one from the page
        if (text.back() == '\n' && sources_.back() < 0) {
            text.pop_back();
            sources_.pop_back();
        }
    }
};

// TextMap.tuples, from what textmap() returned
py::object text_pairs(py::str text, py::list chars, py::bytes sources) {
    PauseGC pause;
    char* data;
    Py_ssize_t bytes;
    if (PyBytes_AsStringAndSize(sources.ptr(), &data, &bytes) < 0) throw py::error_already_set();
    Py_ssize_t n = PyUnicode_GET_LENGTH(text.ptr());
    if (bytes != n * (Py_ssize_t)sizeof(int)) throw Bail{"text and characters differ in length"};
    py::object blank = own(Py_BuildValue("(sO)", " ", Py_None)), newline = own(Py_BuildValue("(sO)", "\n", Py_None));
    py::object out = own(PyList_New(n));
    for (Py_ssize_t i = 0; i < n; i++) {
        int source;
        std::memcpy(&source, data + i * (Py_ssize_t)sizeof(int), sizeof(int));
        Py_UCS4 letter = PyUnicode_READ_CHAR(text.ptr(), i);
        py::object pair = letter == '\n' ? newline : blank;
        if (source >= 0) {
            if (source >= PyList_GET_SIZE(chars.ptr())) throw Bail{"no such character"};
            pair = own(PyTuple_Pack(2, own(PyUnicode_FromOrdinal((int)letter)).ptr(), PyList_GET_ITEM(chars.ptr(), source)));
        }
        PyList_SET_ITEM(out.ptr(), i, pair.release().ptr());
    }
    return out;
}

long long count_chars(const py::dict& options, const char* name, const char* length_name, Num density) {
    Num chars = finite_or_inf(options[name].ptr()), length = finite_or_inf(options[length_name].ptr());
    if (chars.v != 0) {
        if (length.v != 0 || !chars.is_int || std::fabs(chars.v) > 1e7) throw Bail{"odd layout size"};
        return (long long)chars.v;
    }
    return py_round(length.v / density.v);
}

// The string of a TextMap and what text_pairs needs for the rest, or None if there are
// no words. `options` holds every argument of to_textmap that matters here.
py::object textmap(py::handle extractor, py::handle input, const py::dict& options) {
    PauseGC pause;
    int wanted = PyObject_IsTrue(options["layout"].ptr());
    if (wanted < 0) throw py::error_already_set();
    py::object bbox = options["layout_bbox"];
    if (!PyTuple_CheckExact(bbox.ptr()) || PyTuple_GET_SIZE(bbox.ptr()) != 4) throw Bail{"odd layout_bbox"};
    Words ws(extractor, input);
    if (ws.words.empty()) return py::none();
    py::object expansions = options["expansions"];
    ws.set.expansions = expansions;
    ws.set.expand_ascii = false;
    ws.set.check_expansions();
    Dir line_dir = to_dir(options["line_dir"]), char_dir = to_dir(options["char_dir"]);
    Num tolerance = finite_or_inf(options["y_tolerance"].ptr());
    if (!wanted) return TextMapBuilder(ws, line_dir, char_dir, tolerance, nullptr).result();

    Layout layout;
    layout.x_density = finite_or_inf(options["x_density"].ptr());
    layout.y_density = finite_or_inf(options["y_density"].ptr());
    if (layout.x_density.v == 0 || layout.y_density.v == 0) throw Bail{"zero density"};
    layout.width_chars = count_chars(options, "layout_width_chars", "layout_width", layout.x_density);
    layout.height_chars = count_chars(options, "layout_height_chars", "layout_height", layout.y_density);
    auto side = [&](int i) { return finite_or_inf(PyTuple_GET_ITEM(bbox.ptr(), i)); };
    Box box{side(0), side(1), side(2), side(3)};
    layout.y_origin = box.side(line_dir) + finite_or_inf(options["y_shift"].ptr());
    layout.x_origin = box.side(char_dir) + finite_or_inf(options["x_shift"].ptr());
    return TextMapBuilder(ws, line_dir, char_dir, tolerance, &layout).result();
}

}  // namespace

void register_text(py::module_& mod) {
    K = new Keys();
    mod.def("word_tuples", &word_tuples);
    mod.def("plain_text", &plain_text);
    mod.def("textmap", &textmap);
    mod.def("text_pairs", &text_pairs);
}
