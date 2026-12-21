// A number that remembers whether Python would have held it as an int or a float.
//
// pdfminer mixes both freely: a page matrix read from "[0 0 612 792]" holds ints,
// and int * int stays an int in the final result. To return exactly what the
// original returns, the engine has to track that, not only the value.
#pragma once
#include <cmath>

namespace speedshim {

struct Num {
    double v = 0;
    bool is_int = true;

    static Num i(double x) { return {x, true}; }
    static Num f(double x) { return {x, false}; }
};

// Thrown whenever the engine meets something it does not reproduce exactly.
// The caller then discards the native result and runs the original Python code.
struct Bail {
    const char* why;
};

inline Num make(double v, bool is_int) {
    if (is_int) {
        // Python ints never overflow. Past 2^53 a double no longer holds them exactly.
        if (std::fabs(v) > 9007199254740992.0) throw Bail{"huge integer"};
        if (v == 0) v = 0;  // Python has no negative zero int
    }
    return {v, is_int};
}

inline Num operator+(Num a, Num b) { return make(a.v + b.v, a.is_int && b.is_int); }
inline Num operator-(Num a, Num b) { return make(a.v - b.v, a.is_int && b.is_int); }
inline Num operator*(Num a, Num b) { return make(a.v * b.v, a.is_int && b.is_int); }
inline Num operator-(Num a) { return make(-a.v, a.is_int); }

// Python's min and max keep the first of equal values, so its type survives too.
inline Num py_min(Num a, Num b) { return b.v < a.v ? b : a; }
inline Num py_max(Num a, Num b) { return b.v > a.v ? b : a; }

struct Point {
    Num x, y;
};

struct Matrix {
    Num a, b, c, d, e, f;
};

struct Rect {
    Num x0, y0, x1, y1;
};

inline Matrix identity() { return {Num::i(1), Num::i(0), Num::i(0), Num::i(1), Num::i(0), Num::i(0)}; }

// The expressions below keep pdfminer.utils' exact order of operations. Floating
// point addition is not associative, so reordering would change the last digit.
inline Matrix mult(const Matrix& m1, const Matrix& m0) {
    return {m0.a * m1.a + m0.c * m1.b,        m0.b * m1.a + m0.d * m1.b,
            m0.a * m1.c + m0.c * m1.d,        m0.b * m1.c + m0.d * m1.d,
            m0.a * m1.e + m0.c * m1.f + m0.e, m0.b * m1.e + m0.d * m1.f + m0.f};
}

inline Matrix translate(const Matrix& m, Num x, Num y) {
    return {m.a, m.b, m.c, m.d, x * m.a + y * m.c + m.e, x * m.b + y * m.d + m.f};
}

inline Point apply_point(const Matrix& m, Point p) {
    return {m.a * p.x + m.c * p.y + m.e, m.b * p.x + m.d * p.y + m.f};
}

inline Rect apply_rect(const Matrix& m, const Rect& r) {
    Point lb = apply_point(m, {r.x0, r.y0}), rb = apply_point(m, {r.x1, r.y0});
    Point rt = apply_point(m, {r.x1, r.y1}), lt = apply_point(m, {r.x0, r.y1});
    return {py_min(py_min(py_min(lb.x, lt.x), rb.x), rt.x), py_min(py_min(py_min(lb.y, rb.y), rt.y), lt.y),
            py_max(py_max(py_max(lb.x, lt.x), rb.x), rt.x), py_max(py_max(py_max(lb.y, rb.y), rt.y), lt.y)};
}

}  // namespace speedshim
