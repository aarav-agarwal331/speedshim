// Page interpreter. Runs a page's drawing operators and builds the same dictionaries
// that pdfplumber's Page.objects holds, without creating pdfminer's layout objects.
//
// Every operator follows pdfminer.pdfinterp. Where pdfminer would log a warning,
// raise, or do something rare, the engine throws Bail instead of imitating it, and
// the caller runs the original code for that page. See docs/DESIGN.md.
#include <pybind11/pybind11.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

#include "lexer.hpp"

namespace py = pybind11;
using namespace speedshim;

namespace {

py::object to_py(Num n) {
    PyObject* o = n.is_int ? PyLong_FromLongLong((long long)n.v) : PyFloat_FromDouble(n.v);
    if (!o) throw py::error_already_set();
    return py::reinterpret_steal<py::object>(o);
}

Num to_num(py::handle h) {
    if (PyFloat_CheckExact(h.ptr())) return Num::f(PyFloat_AS_DOUBLE(h.ptr()));
    if (PyLong_CheckExact(h.ptr())) {
        double d = PyLong_AsDouble(h.ptr());
        if (PyErr_Occurred()) throw py::error_already_set();
        return make(d, true);
    }
    throw Bail{"not a plain number"};
}

Matrix to_matrix(py::handle h) {
    auto s = py::reinterpret_borrow<py::sequence>(h);
    if (s.size() != 6) throw Bail{"odd matrix"};
    return {to_num(s[0]), to_num(s[1]), to_num(s[2]), to_num(s[3]), to_num(s[4]), to_num(s[5])};
}

py::tuple to_py(const Matrix& m) {
    return py::make_tuple(to_py(m.a), to_py(m.b), to_py(m.c), to_py(m.d), to_py(m.e), to_py(m.f));
}

py::object utf8(const std::string& s) {
    PyObject* o = PyUnicode_DecodeUTF8(s.data(), (Py_ssize_t)s.size(), nullptr);
    if (!o) {
        PyErr_Clear();
        throw Bail{"name is not UTF-8"};
    }
    return py::reinterpret_steal<py::object>(o);
}

// Interned key strings: dictionary writes then compare pointers, not characters.
struct Keys {
#define KEYS(X) X(matrix) X(fontname) X(adv) X(upright) X(x0) X(y0) X(x1) X(y1) X(width) X(height) X(size) \
    X(mcid) X(tag) X(object_type) X(page_number) X(ncs) X(text) X(stroking_color) X(non_stroking_color)     \
    X(top) X(bottom) X(doctop) X(pts) X(linewidth) X(stroke) X(fill) X(evenodd) X(path) X(dash)             \
    X(line) X(rect) X(curve) X(m) X(l) X(c) X(v) X(y) X(h)
#define X(k) PyObject* k = PyUnicode_InternFromString(#k);
    KEYS(X)
#undef X
    PyObject* char_ = PyUnicode_InternFromString("char");
};
Keys* K;

void put(PyObject* d, PyObject* k, py::handle v) {
    if (PyDict_SetItem(d, k, v.ptr()) < 0) throw py::error_already_set();
}
void put(PyObject* d, PyObject* k, Num n) { put(d, k, to_py(n)); }

// What the engine knows about one font. Python answers each question once per
// character code, and the answer is kept here.
class Font {
public:
    Font(py::object info) : info_(std::move(info)) {
        name = info_.attr("name");
        descent = to_num(info_.attr("descent"));
        multibyte = info_.attr("multibyte").cast<bool>();
        code_bytes = info_.attr("code_bytes").cast<int>();
        small_.resize(256);
    }
    struct Glyph {
        py::object text;
        Num width;
        bool known = false;
    };
    const Glyph& glyph(int cid) {
        Glyph& g = cid < 256 && cid >= 0 ? small_[cid] : large_[cid];
        if (!g.known) {
            py::tuple t = info_.attr("glyph")(cid);
            g.text = t[0];
            g.width = to_num(t[1]);
            g.known = true;
        }
        return g;
    }
    template <class F>
    void decode(const std::string& s, F&& each) {
        if (code_bytes == 1) {
            for (unsigned char c : s) each(c);
        } else if (code_bytes == 2) {
            for (size_t i = 0; i + 1 < s.size(); i += 2) each((unsigned char)s[i] << 8 | (unsigned char)s[i + 1]);
        } else {
            for (py::handle cid : info_.attr("decode")(py::bytes(s))) each(cid.cast<int>());
        }
    }
    py::object name;
    Num descent;
    bool multibyte;

private:
    py::object info_;
    int code_bytes;
    std::vector<Glyph> small_;
    std::unordered_map<int, Glyph> large_;
};

struct ColorSpace {
    py::object name;     // as pdfminer has it
    py::object decoded;  // as pdfplumber reports it
    int n = 0;
    bool pattern = false;
};

struct TextState {
    std::shared_ptr<Font> font;
    Num fontsize = Num::i(0), charspace = Num::i(0), wordspace = Num::i(0), scaling = Num::i(100);
    Num leading = Num::i(0), rise = Num::i(0);
    Matrix matrix = identity();
    Point line{Num::i(0), Num::i(0)};
};

struct GraphicState {
    Num linewidth = Num::i(0);
    py::object dash = py::none();
    py::object scolor = py::int_(0), ncolor = py::int_(0);
    std::shared_ptr<ColorSpace> scs, ncs;
};

struct Segment {
    char op;
    double v[6];
    int n;
};

enum Op : int {
    OP_NONE, q, Q, cm, w, J, j, M, d, ri, i, gs, m, l, c, v, y, h, re, S, s, f, F, f_, B, B_, b, b_, n, W, W_, CS, cs,
    G, g, RG, rg, OP_K, k, SCN, scn, sh, BT, ET, BX, EX, MP, DP, BMC, BDC, EMC, Tc, Tw, Tz, TL, Tf, Tr, Ts, Td, TD, Tm,
    T_, TJ, Tj, quote, dquote, EI, Do
};
struct OpInfo {
    Op op;
    int nargs;
};
const std::unordered_map<std::string, OpInfo> OPS = {
    {"q", {q, 0}}, {"Q", {Q, 0}}, {"cm", {cm, 6}}, {"w", {w, 1}}, {"J", {J, 1}}, {"j", {j, 1}}, {"M", {M, 1}},
    {"d", {d, 2}}, {"ri", {ri, 1}}, {"i", {i, 1}}, {"gs", {gs, 1}}, {"m", {m, 2}}, {"l", {l, 2}}, {"c", {c, 6}},
    {"v", {v, 4}}, {"y", {y, 4}}, {"h", {h, 0}}, {"re", {re, 4}}, {"S", {S, 0}}, {"s", {s, 0}}, {"f", {f, 0}},
    {"F", {F, 0}}, {"f*", {f_, 0}}, {"B", {B, 0}}, {"B*", {B_, 0}}, {"b", {b, 0}}, {"b*", {b_, 0}}, {"n", {n, 0}},
    {"W", {W, 0}}, {"W*", {W_, 0}}, {"CS", {CS, 1}}, {"cs", {cs, 1}}, {"G", {G, 1}}, {"g", {g, 1}}, {"RG", {RG, 3}},
    {"rg", {rg, 3}}, {"K", {OP_K, 4}}, {"k", {k, 4}}, {"SCN", {SCN, 0}}, {"scn", {scn, 0}}, {"SC", {SCN, 0}},
    {"sc", {scn, 0}}, {"sh", {sh, 1}}, {"BT", {BT, 0}}, {"ET", {ET, 0}}, {"BX", {BX, 0}}, {"EX", {EX, 0}},
    {"MP", {MP, 1}}, {"DP", {DP, 2}}, {"BMC", {BMC, 1}}, {"BDC", {BDC, 2}}, {"EMC", {EMC, 0}}, {"Tc", {Tc, 1}},
    {"Tw", {Tw, 1}}, {"Tz", {Tz, 1}}, {"TL", {TL, 1}}, {"Tf", {Tf, 2}}, {"Tr", {Tr, 1}}, {"Ts", {Ts, 1}},
    {"Td", {Td, 2}}, {"TD", {TD, 2}}, {"Tm", {Tm, 6}}, {"T*", {T_, 0}}, {"TJ", {TJ, 1}}, {"Tj", {Tj, 1}},
    {"'", {quote, 1}}, {"\"", {dquote, 3}}, {"EI", {EI, 1}}, {"Do", {Do, 1}},
};

class Engine {
public:
    Engine(py::object page_number, py::object mb_x0, py::object mb_top, py::object height, py::object doctop,
           py::object decode_text)
        : page_number_(std::move(page_number)), mb_x0_(to_num(mb_x0)), mb_top_(to_num(mb_top)),
          height_(to_num(height)), doctop_(to_num(doctop)), decode_text_(std::move(decode_text)) {}

    // Runs one content stream list. `env` answers questions about named resources
    // and handles XObjects, which may call run() again for nested forms.
    void run(py::list streams, py::object env, py::object ctm);

    py::dict objects() const { return objects_; }
    // For images, which Python builds. They end up as the last object of their own
    // figure, so later marked-content tags must not touch them.
    void add(py::object kind, py::object obj) {
        push(kind.ptr(), obj);
        last_ = py::object();
    }
    void set_last_none() { last_ = py::object(); }
    py::object mcid() const { return mcid_; }
    py::object tag() const { return tag_; }

private:
    friend struct Interp;
    void push(PyObject* kind, const py::object& obj) {
        PyObject* list = PyDict_GetItemWithError(objects_.ptr(), kind);
        if (!list) {
            py::list fresh;
            put(objects_.ptr(), kind, fresh);
            list = PyDict_GetItemWithError(objects_.ptr(), kind);
        }
        if (PyList_Append(list, obj.ptr()) < 0) throw py::error_already_set();
        last_ = obj;
    }
    void place(PyObject* d, const Rect& r) {
        Num top = (height_ - r.y1) + mb_top_;
        put(d, K->x0, mb_x0_.v != 0 ? r.x0 + mb_x0_ : r.x0);
        put(d, K->y0, r.y0);
        put(d, K->x1, mb_x0_.v != 0 ? r.x1 + mb_x0_ : r.x1);
        put(d, K->y1, r.y1);
        put(d, K->width, r.x1 - r.x0);
        put(d, K->height, r.y1 - r.y0);
        put(d, K->top, top);
        put(d, K->bottom, (height_ - r.y0) + mb_top_);
        put(d, K->doctop, doctop_ + top);
    }

    py::object page_number_;
    Num mb_x0_, mb_top_, height_, doctop_;
    py::object decode_text_;
    py::dict objects_;
    py::object last_;  // newest object of the current figure, if it is one we report
    py::object mcid_ = py::none(), tag_ = py::none();
    std::unordered_map<std::string, py::object> tags_;
    // pdfminer keeps the matrix used for drawing on the output device, which forms
    // share with the page. A form does not put it back, so whatever the page draws
    // next still uses the form's matrix until a "cm" or "Q". Real PDFs hit this.
    Matrix device_ctm_ = identity();
};

struct Interp {
    Engine& e;
    py::object env;
    Matrix ctm;
    TextState ts;
    GraphicState gst;
    struct Saved {
        Matrix ctm;
        TextState ts;
        GraphicState gst;
    };
    std::vector<Saved> stack;
    std::vector<Val> args;
    std::vector<Segment> path;
    std::unordered_map<std::string, std::shared_ptr<Font>> fonts;
    std::unordered_map<std::string, std::shared_ptr<ColorSpace>> spaces;

    Interp(Engine& e, py::object env, Matrix ctm) : e(e), env(std::move(env)), ctm(ctm) {
        gst.scs = gst.ncs = make_space(this->env.attr("default_space")());
        e.device_ctm_ = ctm;
    }

    static std::shared_ptr<ColorSpace> make_space(py::object info) {
        auto r = std::make_shared<ColorSpace>();
        py::tuple t = info;
        r->name = t[0];
        r->decoded = t[1];
        r->n = t[2].cast<int>();
        r->pattern = py::isinstance<py::str>(t[0]) && t[0].cast<std::string>() == "Pattern";
        return r;
    }

    // --- argument conversion ---------------------------------------------------

    static double number(const Val& v) {
        if (!v.is_number()) throw Bail{"operand is not a number"};
        return v.num;
    }
    // Names only appear in inline image dictionaries, which need pdfminer's literals.
    static py::object value(const Val& v, const py::object& literal = py::object()) {
        switch (v.kind) {
            case Val::Int: return to_py(Num::i(v.num));
            case Val::Float: return py::float_(v.num);
            case Val::Bool: return py::bool_(v.num != 0);
            case Val::Bytes: return py::bytes(v.str);
            case Val::Name:
                if (!literal) throw Bail{"name used as a value"};
                return literal(utf8(v.str));
            case Val::Array: {
                py::list r;
                for (auto& x : v.items) r.append(value(x, literal));
                return r;
            }
            case Val::Dict: return dict(v.items, literal);
            default: throw Bail{"unexpected value"};
        }
    }
    static py::dict dict(const std::vector<Val>& items, const py::object& literal = py::object()) {
        py::dict r;
        for (size_t k = 0; k < items.size(); k += 2) {
            if (items[k].kind != Val::Name) throw Bail{"dictionary key is not a name"};
            r[utf8(items[k].str)] = value(items[k + 1], literal);
        }
        return r;
    }

    // --- resources -------------------------------------------------------------

    std::shared_ptr<ColorSpace> space(const std::string& name) {
        auto it = spaces.find(name);
        if (it != spaces.end()) return it->second;
        py::object info = env.attr("space")(utf8(name));
        return spaces[name] = info.is_none() ? nullptr : make_space(info);
    }

    // --- colour ----------------------------------------------------------------

    static py::object color(const std::vector<Val>& a) {
        for (auto& x : a) {
            if (x.kind == Val::Bytes) throw Bail{"string used as a colour"};
            if (!x.is_number()) throw Bail{"colour component is not a number"};
        }
        if (a.size() == 1) return py::float_(a[0].num);
        if (a.size() == 3) return py::make_tuple(a[0].num, a[1].num, a[2].num);
        if (a.size() == 4) return py::make_tuple(a[0].num, a[1].num, a[2].num, a[3].num);
        throw Bail{"unsupported number of colour components"};
    }
    void set_color(const ColorSpace& cs, py::object& target) {
        std::vector<Val> a = pop(cs.n);
        if ((int)a.size() != cs.n) throw Bail{"too few colour components"};
        if (!cs.pattern) {
            target = color(a);
        } else {
            if (a.size() != 1 || a[0].kind != Val::Name) throw Bail{"unusual pattern colour"};
            target = utf8(a[0].str);
        }
    }
    void device_color(const char* name, const std::vector<Val>& a, bool stroke) {
        auto cs = space(name);
        if (!cs) throw Bail{"missing device colour space"};
        (stroke ? gst.scolor : gst.ncolor) = color(a);
        (stroke ? gst.scs : gst.ncs) = cs;
    }

    // --- marked content --------------------------------------------------------

    void begin_tag(const Val& name, const Val* props) {
        if (name.kind != Val::Name) throw Bail{"tag is not a name"};
        py::object& t = e.tags_[name.str];
        if (!t) t = e.decode_text_(utf8(name.str));
        e.tag_ = t;
        e.mcid_ = py::none();
        if (props && props->kind == Val::Dict)
            for (size_t k = 0; k < props->items.size(); k += 2)
                if (props->items[k].kind == Val::Name && props->items[k].str == "MCID") e.mcid_ = value(props->items[k + 1]);
    }

    // --- text ------------------------------------------------------------------

    void show(const Val* items, size_t count);

    // --- paths -----------------------------------------------------------------

    void paint(bool stroke, bool fill, bool evenodd) {
        size_t moves = 0;
        for (auto& p : path) moves += p.op == 'm';
        if (path.empty() || path[0].op != 'm') {
            // pdfminer skips paths that don't start with a move
        } else if (moves == 1) {
            subpath(path.data(), path.size(), stroke, fill, evenodd);
        } else {
            for (size_t a = 0; a < path.size();) {
                size_t z = a + 1;
                while (z < path.size() && path[z].op != 'm') z++;
                if (z - a > 1) subpath(&path[a], z - a, stroke, fill, evenodd);
                a = z;
            }
        }
        // pdfplumber tags whatever object came last, even one from an earlier operator
        if (e.last_) {
            put(e.last_.ptr(), K->mcid, e.mcid_);
            put(e.last_.ptr(), K->tag, e.tag_);
        }
        path.clear();
    }

    py::object flipped(const Point& p) {
        return py::make_tuple(to_py(e.mb_x0_ + p.x), to_py(e.mb_top_ + e.height_ - p.y));
    }

    void subpath(const Segment* p, size_t count, bool stroke, bool fill, bool evenodd) {
        std::vector<Point> pts;
        std::string shape;
        py::list out_path;
        for (size_t k = 0; k < count; k++) {
            shape += p[k].op;
            const Segment& end = p[k].op == 'h' ? p[0] : p[k];
            pts.push_back(apply_point(e.device_ctm_, Point{Num::f(end.v[end.n - 2]), Num::f(end.v[end.n - 1])}));
            py::tuple t(1 + p[k].n / 2);
            t[0] = py::reinterpret_borrow<py::object>(letter(p[k].op));
            for (int a = 0; a < p[k].n; a += 2)
                t[1 + a / 2] = flipped(apply_point(e.device_ctm_, Point{Num::f(p[k].v[a]), Num::f(p[k].v[a + 1])}));
            out_path.append(t);
        }
        auto same = [&](size_t a, size_t z) { return pts[a].x.v == pts[z].x.v && pts[a].y.v == pts[z].y.v; };
        if (shape.size() > 3 && shape.compare(shape.size() - 2, 2, "lh") == 0 && same(pts.size() - 2, 0)) {
            shape = shape.substr(0, shape.size() - 2) + "h";
            pts.pop_back();
        }
        PyObject* kind = K->curve;
        if (shape == "mlh" || shape == "ml") {
            kind = K->line;
            pts.resize(2);
        } else if (shape == "mlllh" || shape == "mllll") {
            auto X = [&](int a) { return pts[a].x.v; };
            auto Y = [&](int a) { return pts[a].y.v; };
            bool square = (X(0) == X(1) && Y(1) == Y(2) && X(2) == X(3) && Y(3) == Y(0)) ||
                          (Y(0) == Y(1) && X(1) == X(2) && Y(2) == Y(3) && X(3) == X(0));
            if (same(0, 4) && square) {
                kind = K->rect;
                Point a = pts[0], z = pts[2];
                pts = {a, {z.x, a.y}, z, {a.x, z.y}};
            }
        }
        const Num inf = Num::i(2147483647);
        Rect r{inf, inf, -inf, -inf};
        py::list out_pts;
        for (auto& pt : pts) {
            r = {py_min(r.x0, pt.x), py_min(r.y0, pt.y), py_max(r.x1, pt.x), py_max(r.y1, pt.y)};
            out_pts.append(flipped(pt));
        }
        py::dict d;
        PyObject* o = d.ptr();
        // Placed first so that the key order matches the original's
        for (PyObject* key : {K->x0, K->y0, K->x1, K->y1, K->width, K->height}) put(o, key, py::none());
        put(o, K->pts, out_pts);
        put(o, K->linewidth, gst.linewidth);
        put(o, K->stroke, py::bool_(stroke));
        put(o, K->fill, py::bool_(fill));
        put(o, K->evenodd, py::bool_(evenodd));
        put(o, K->stroking_color, gst.scolor);
        put(o, K->non_stroking_color, gst.ncolor);
        put(o, K->mcid, e.mcid_);
        put(o, K->tag, e.tag_);
        put(o, K->object_type, kind);
        put(o, K->page_number, e.page_number_);
        put(o, K->path, out_path);
        put(o, K->dash, gst.dash);
        e.place(o, r);
        e.push(kind, d);
    }

    static PyObject* letter(char op) {
        switch (op) {
            case 'm': return K->m;
            case 'l': return K->l;
            case 'c': return K->c;
            case 'v': return K->v;
            case 'y': return K->y;
            default: return K->h;
        }
    }

    // --- operators -------------------------------------------------------------

    std::vector<Val> pop(size_t count) {
        count = std::min(count, args.size());
        std::vector<Val> r(std::make_move_iterator(args.end() - count), std::make_move_iterator(args.end()));
        args.resize(args.size() - count);
        return r;
    }
    void segment(char op, const std::vector<Val>& a) {
        Segment sg{op, {}, (int)a.size()};
        for (size_t k = 0; k < a.size(); k++) sg.v[k] = number(a[k]);
        path.push_back(sg);
    }
    void next_line(Num tx, Num ty) {
        Matrix& t = ts.matrix;
        Num ne = tx * t.a + ty * t.c + t.e, nf = tx * t.b + ty * t.d + t.f;
        t.e = ne;
        t.f = nf;
        ts.line = {Num::i(0), Num::i(0)};
    }
    void execute(OpInfo op);
    void loop(Lexer& lex) {
        Val val;
        while (lex.next(val)) {
            if (val.kind != Val::Keyword) {
                args.push_back(std::move(val));
                val = Val();
                continue;
            }
            auto it = OPS.find(val.str);
            if (it != OPS.end()) execute(it->second);
            // pdfminer ignores unknown operators and leaves their operands in place,
            // but its method lookup would also accept names such as "f_a"
            // and, after dropping bytes that aren't UTF-8, names such as "Tf\x95"
            else if (std::any_of(val.str.begin(), val.str.end(), [](char ch) { return ch == '_' || (unsigned char)ch > 126; }))
                throw Bail{"odd operator"};
        }
    }
};

void Interp::execute(OpInfo op) {
    std::vector<Val> a;
    if (op.nargs) {
        a = pop(op.nargs);
        if ((int)a.size() != op.nargs) return;
    }
    auto N = [&](int k) { return Num::f(number(a[k])); };
    switch (op.op) {
        case q: stack.push_back({ctm, ts, gst}); break;
        case Q:
            if (!stack.empty()) {
                ctm = e.device_ctm_ = stack.back().ctm;
                ts = std::move(stack.back().ts);
                gst = std::move(stack.back().gst);
                stack.pop_back();
            }
            break;
        case cm: ctm = e.device_ctm_ = mult({N(0), N(1), N(2), N(3), N(4), N(5)}, ctm); break;
        case w: {
            double scale = std::pow(std::pow(ctm.a.v, 2.0) + std::pow(ctm.b.v, 2.0), 0.5);
            gst.linewidth = Num::f(number(a[0]) * scale);
            break;
        }
        case d: gst.dash = py::make_tuple(value(a[0]), value(a[1])); break;

        case m: segment('m', a); break;
        case l: segment('l', a); break;
        case c: segment('c', a); break;
        case v: segment('v', a); break;
        case y: segment('y', a); break;
        case h: path.push_back({'h', {}, 0}); break;
        case re: {
            double x = number(a[0]), y = number(a[1]), w = number(a[2]), h = number(a[3]);
            path.push_back({'m', {x, y}, 2});
            path.push_back({'l', {x + w, y}, 2});
            path.push_back({'l', {x + w, y + h}, 2});
            path.push_back({'l', {x, y + h}, 2});
            path.push_back({'h', {}, 0});
            break;
        }
        case s: path.push_back({'h', {}, 0}); [[fallthrough]];
        case S: paint(true, false, false); break;
        case f: paint(false, true, false); break;
        case f_: paint(false, true, true); break;
        case b: path.push_back({'h', {}, 0}); [[fallthrough]];
        case B: paint(true, true, false); break;
        case b_: path.push_back({'h', {}, 0}); [[fallthrough]];
        case B_: paint(true, true, true); break;
        case n: path.clear(); break;

        case CS: case cs: {
            if (a[0].kind != Val::Name) throw Bail{"colour space is not a name"};
            if (auto found = space(a[0].str)) (op.op == CS ? gst.scs : gst.ncs) = found;
            break;
        }
        case G: device_color("DeviceGray", a, true); break;
        case g: device_color("DeviceGray", a, false); break;
        case RG: device_color("DeviceRGB", a, true); break;
        case rg: device_color("DeviceRGB", a, false); break;
        case OP_K: device_color("DeviceCMYK", a, true); break;
        case k: device_color("DeviceCMYK", a, false); break;
        case SCN: set_color(*gst.scs, gst.scolor); break;
        case scn: set_color(*gst.ncs, gst.ncolor); break;

        case BT:
            ts.matrix = identity();
            ts.line = {Num::i(0), Num::i(0)};
            break;
        case MP: case DP:
            if (a[0].kind != Val::Name) throw Bail{"tag is not a name"};
            break;
        case BMC: begin_tag(a[0], nullptr); break;
        case BDC: begin_tag(a[0], &a[1]); break;
        case EMC: e.tag_ = e.mcid_ = py::none(); break;

        case Tc: ts.charspace = N(0); break;
        case Tw: ts.wordspace = N(0); break;
        case Tz: ts.scaling = N(0); break;
        case TL: ts.leading = -N(0); break;
        case Tr: number(a[0]); break;
        case Ts: ts.rise = N(0); break;
        case Tf: {
            if (a[0].kind != Val::Name) throw Bail{"font is not a name"};
            auto it = fonts.find(a[0].str);
            if (it == fonts.end())
                it = fonts.emplace(a[0].str, env.attr("font")(utf8(a[0].str)).cast<std::shared_ptr<Font>>()).first;
            ts.font = it->second;
            ts.fontsize = N(1);
            break;
        }
        case Td: next_line(N(0), N(1)); break;
        case TD: next_line(N(0), N(1)); ts.leading = N(1); break;
        case Tm:
            ts.matrix = {N(0), N(1), N(2), N(3), N(4), N(5)};
            ts.line = {Num::i(0), Num::i(0)};
            break;
        case dquote:
            ts.wordspace = N(0);
            ts.charspace = N(1);
            // pdfminer's " operator does not move to the next line
            show(&a[2], 1);
            break;
        case quote: case T_: {
            Matrix& t = ts.matrix;
            t.e = ts.leading * t.c + t.e;
            t.f = ts.leading * t.d + t.f;
            ts.line = {Num::i(0), Num::i(0)};
            if (op.op == quote) show(&a[0], 1);
            break;
        }
        case TJ:
            if (a[0].kind != Val::Array) throw Bail{"TJ operand is not an array"};
            show(a[0].items.data(), a[0].items.size());
            break;
        case Tj: show(&a[0], 1); break;

        case EI:
            if (a[0].kind == Val::InlineImage) {
                env.attr("inline_image")(dict(a[0].items, env.attr("literal")), py::bytes(a[0].str), to_py(e.device_ctm_));
            }
            break;
        case Do:
            if (a[0].kind != Val::Name) throw Bail{"XObject is not a name"};
            env.attr("xobject")(utf8(a[0].str), to_py(ctm), to_py(e.device_ctm_));
            break;
        default: break;  // operators pdfminer accepts and does nothing with
    }
}

void Interp::show(const Val* items, size_t count) {
    if (!ts.font) return;
    Font& font = *ts.font;
    const Matrix matrix = mult(ts.matrix, e.device_ctm_);
    const Num scaling = ts.scaling * Num::f(0.01);
    const Num charspace = ts.charspace * scaling;
    const Num wordspace = font.multibyte ? Num::i(0) : ts.wordspace * scaling;
    const Num dxscale = Num::f(0.001) * ts.fontsize * scaling;
    const Num low = font.descent * ts.fontsize + ts.rise, high = low + ts.fontsize;
    const bool upright = (matrix.a * matrix.d * scaling).v > 0 && (matrix.b * matrix.c).v <= 0;

    // All characters shown by one operator share most of their values. Copying a
    // prepared dictionary is much cheaper than inserting 24 keys each time.
    py::dict base;
    py::object a, b_, c_, d_;
    auto prepare = [&] {
        a = to_py(matrix.a); b_ = to_py(matrix.b); c_ = to_py(matrix.c); d_ = to_py(matrix.d);
        PyObject* o = base.ptr();
        put(o, K->matrix, py::none());
        put(o, K->fontname, font.name);
        put(o, K->adv, py::none());
        put(o, K->upright, py::bool_(upright));
        for (PyObject* key : {K->x0, K->y0, K->x1, K->y1, K->width, K->height, K->size}) put(o, key, py::none());
        put(o, K->mcid, e.mcid_);
        put(o, K->tag, e.tag_);
        put(o, K->object_type, K->char_);
        put(o, K->page_number, e.page_number_);
        put(o, K->ncs, gst.ncs->decoded);
        put(o, K->text, py::none());
        auto as_tuple = [](const py::object& col) -> py::object {
            return py::isinstance<py::tuple>(col) ? col : py::make_tuple(col);
        };
        put(o, K->stroking_color, as_tuple(gst.scolor));
        put(o, K->non_stroking_color, as_tuple(gst.ncolor));
        for (PyObject* key : {K->top, K->bottom, K->doctop}) put(o, key, py::none());
    };

    Num x = ts.line.x;
    const Num y = ts.line.y;
    bool need_space = false;
    for (size_t k = 0; k < count; k++) {
        const Val& item = items[k];
        if (item.is_number()) {
            x = x - make(item.num, item.kind != Val::Float) * dxscale;
            need_space = true;
            continue;
        }
        if (item.kind != Val::Bytes) throw Bail{"unexpected item in shown text"};
        font.decode(item.str, [&](int cid) {
            if (need_space) x = x + charspace;
            if (!base.size()) prepare();
            const Font::Glyph& glyph = font.glyph(cid);
            const Matrix at = translate(matrix, x, y);
            const Num adv = glyph.width * ts.fontsize * scaling;
            Rect r = apply_rect(at, Rect{Num::i(0), low, adv, high});
            if (r.x1.v < r.x0.v) std::swap(r.x0, r.x1);
            if (r.y1.v < r.y0.v) std::swap(r.y0, r.y1);

            py::object ch = py::reinterpret_steal<py::object>(PyDict_Copy(base.ptr()));
            if (!ch) throw py::error_already_set();
            PyObject* o = ch.ptr();
            put(o, K->matrix, py::make_tuple(a, b_, c_, d_, to_py(at.e), to_py(at.f)));
            put(o, K->adv, adv);
            e.place(o, r);
            put(o, K->size, r.y1 - r.y0);
            put(o, K->text, glyph.text);
            e.push(K->char_, ch);

            x = x + adv;
            if (cid == 32 && wordspace.v != 0) x = x + wordspace;
            need_space = true;
        });
    }
    ts.line = {x, y};
}

// A page can hold thousands of new dictionaries, none of them garbage. Python's cycle
// collector would scan them again and again while they are being made.
struct PauseGC {
    bool was_on = PyGC_Disable();
    ~PauseGC() {
        if (was_on) PyGC_Enable();
    }
};

void Engine::run(py::list streams, py::object env, py::object ctm) {
    std::vector<std::string_view> views;
    for (py::handle s : streams) {
        char* p;
        Py_ssize_t size;
        if (PyBytes_AsStringAndSize(s.ptr(), &p, &size) < 0) throw py::error_already_set();
        views.emplace_back(p, (size_t)size);
    }
    PauseGC pause;
    Lexer lex(views);
    Interp interp(*this, std::move(env), to_matrix(ctm));
    interp.loop(lex);
}

// PSBaseParser.nexttoken for the common case: no token is half read and the next one
// ends inside the current buffer. Anything else goes to the original method, which
// has not been disturbed because only `charpos` is ever changed here.
class TokenMethod {
public:
    TokenMethod(py::object original, py::object parse_main, py::object literal, py::object keyword)
        : original_(std::move(original)), parse_main_(std::move(parse_main)), literal_(std::move(literal)),
          keyword_(std::move(keyword)) {}

    py::object call(py::handle self) {
        py::object result = fast(self);
        return result ? result : original_(self);
    }

private:
    py::object fast(py::handle self) {
        static PyObject *tokens = PyUnicode_InternFromString("_tokens"), *buf = PyUnicode_InternFromString("buf"),
                        *charpos = PyUnicode_InternFromString("charpos"), *bufpos = PyUnicode_InternFromString("bufpos"),
                        *parse1 = PyUnicode_InternFromString("_parse1");
        auto get = [&](PyObject* name) {
            PyObject* o = PyObject_GetAttr(self.ptr(), name);
            if (!o) throw py::error_already_set();
            return py::reinterpret_steal<py::object>(o);
        };
        py::object waiting = get(tokens), state = get(parse1), data = get(buf);
        if (!PyList_CheckExact(waiting.ptr()) || PyList_GET_SIZE(waiting.ptr()) || !PyMethod_Check(state.ptr()) ||
            PyMethod_GET_FUNCTION(state.ptr()) != parse_main_.ptr() || !PyBytes_CheckExact(data.ptr()))
            return {};
        size_t at = get(charpos).cast<size_t>(), size = (size_t)PyBytes_GET_SIZE(data.ptr());
        if (at >= size) return {};
        // Kept between calls to reuse their memory, and one per thread because Python may
        // switch threads while literal_ or keyword_ runs
        thread_local std::vector<std::string_view> views;
        thread_local Val val;
        views.assign(1, std::string_view(PyBytes_AS_STRING(data.ptr()), size));
        Lexer lex(views);
        const char* punct;
        size_t start, end;
        py::object value;
        try {
            if (!lex.token_at(at, val, punct, start, end)) return {};
            if (punct) value = cached(keywords_, punct, true);
            else if (val.kind == Val::Name) value = cached(literals_, val.str, false);
            else if (val.kind == Val::Keyword) value = cached(keywords_, val.str, true);
            else value = Interp::value(val);
        } catch (const Bail&) {
            return {};
        }
        long long base = get(bufpos).cast<long long>();
        if (PyObject_SetAttr(self.ptr(), charpos, py::int_(end).ptr()) < 0) throw py::error_already_set();
        return py::make_tuple(base + (long long)start, value);
    }
    py::object cached(std::unordered_map<std::string, py::object>& map, const std::string& key, bool keyword) {
        auto it = map.find(key);
        if (it != map.end()) return it->second;
        py::object o = keyword ? keyword_(py::bytes(key)) : literal_(utf8(key));
        map.emplace(key, o);
        return o;
    }

    py::object original_, parse_main_, literal_, keyword_;
    std::unordered_map<std::string, py::object> literals_, keywords_;
};

// The tokenizer on its own, for everything that uses pdfminer without pdfplumber.
// Returns pdfminer's own literal and keyword objects, made by the given functions.
py::list tokens(py::list streams, py::object literal, py::object keyword, py::object stream) {
    std::vector<std::string_view> views;
    for (py::handle s : streams) {
        char* p;
        Py_ssize_t size;
        if (PyBytes_AsStringAndSize(s.ptr(), &p, &size) < 0) throw py::error_already_set();
        views.emplace_back(p, (size_t)size);
    }
    std::unordered_map<std::string, py::object> literals, keywords;
    std::function<py::object(const Val&)> convert = [&](const Val& v) -> py::object {
        switch (v.kind) {
            case Val::Name: {
                py::object& o = literals[v.str];
                if (!o) o = literal(utf8(v.str));
                return o;
            }
            case Val::Keyword: {
                py::object& o = keywords[v.str];
                if (!o) o = keyword(py::bytes(v.str));
                return o;
            }
            case Val::Array: {
                py::list r(v.items.size());
                for (size_t k = 0; k < v.items.size(); k++) r[k] = convert(v.items[k]);
                return r;
            }
            case Val::Dict: case Val::InlineImage: {
                py::dict r;
                for (size_t k = 0; k < v.items.size(); k += 2) {
                    if (v.items[k].kind != Val::Name) throw Bail{"dictionary key is not a name"};
                    r[utf8(v.items[k].str)] = convert(v.items[k + 1]);
                }
                if (v.kind == Val::Dict) return r;
                return stream(r, py::bytes(v.str));
            }
            default: return Interp::value(v);
        }
    };
    Lexer lex(views);
    py::list out;
    for (Val v; lex.next(v); v = Val()) out.append(convert(v));
    return out;
}

}  // namespace

PYBIND11_MODULE(_pdf, mod) {
    K = new Keys();
    static py::exception<int> unsupported(mod, "Unsupported");
    py::register_exception_translator([](std::exception_ptr p) {
        try {
            if (p) std::rethrow_exception(p);
        } catch (const Bail& b) {
            PyErr_SetString(unsupported.ptr(), b.why);
        }
    });
    mod.def("tokens", &tokens);
    // Returned as a function so that Python binds it to instances like any method
    mod.def("token_method", [](py::object original, py::object parse_main, py::object literal, py::object keyword) {
        auto m = std::make_shared<TokenMethod>(original, parse_main, literal, keyword);
        return py::cpp_function([m](py::handle self) { return m->call(self); }, py::is_method(py::none()));
    });
    py::class_<Font, std::shared_ptr<Font>>(mod, "Font").def(py::init<py::object>());
    py::class_<Engine>(mod, "Engine")
        .def(py::init<py::object, py::object, py::object, py::object, py::object, py::object>())
        .def("run", &Engine::run)
        .def("add", &Engine::add)
        .def("end_figure", &Engine::set_last_none)
        .def_property_readonly("objects", &Engine::objects)
        .def_property_readonly("mcid", &Engine::mcid)
        .def_property_readonly("tag", &Engine::tag);
}
