#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "lexer.hpp"

namespace speedshim {
namespace {

// One lookup per byte instead of a chain of comparisons.
enum : unsigned char { SPACE = 1, DIGIT = 2, ALPHA = 4, DELIM = 8 };
struct Table {
    unsigned char t[256] = {};
    Table() {
        for (int c : {' ', '\t', '\n', '\r', '\f', '\v'}) t[c] = SPACE | DELIM;
        for (int c = '0'; c <= '9'; c++) t[c] = DIGIT;
        for (int c = 'a'; c <= 'z'; c++) t[c] = t[c - 32] = ALPHA;
        for (const char* p = "#/%[]()<>{}"; *p; p++) t[(unsigned char)*p] = DELIM;
    }
};
const Table table;

inline bool is(char c, int cls) { return table.t[(unsigned char)c] & cls; }

inline int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

enum { NONE = 0, ARR_OPEN, ARR_CLOSE, DICT_OPEN, DICT_CLOSE, PROC_OPEN, PROC_CLOSE };

}  // namespace

void Lexer::number(Val& out) {
    // Sign, digits, and at most one dot. The mantissa is collected as an integer so
    // that short decimals, nearly all of them, need one exact division and no parser.
    static const double pow10[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    size_t start = i_, n = s_.size();
    bool neg = s_[i_] == '-', dot = s_[i_] == '.';
    int digits = is(s_[i_], DIGIT), frac = 0;
    unsigned long long m = digits ? s_[i_] - '0' : 0;
    for (i_++; i_ < n; i_++) {
        char c = s_[i_];
        if (is(c, DIGIT)) {
            if (digits < 18) m = m * 10 + (c - '0');
            digits++;
            frac += dot;
        } else if (c == '.' && !dot) {
            dot = true;
        } else {
            break;
        }
    }
    if (!digits) {
        out.kind = Val::Keyword;  // pdfminer drops a lone sign or dot
        out.str.clear();
        return;
    }
    if (!dot) {
        if (digits > 15) throw Bail{"huge integer"};
        out.kind = Val::Int;
        // Negated as an integer, because "-0" is the int 0 and must not become -0.0
        out.num = (double)(neg ? -(long long)m : (long long)m);
        return;
    }
    out.kind = Val::Float;
    if (digits <= 15) {
        // Both operands are exact doubles, so IEEE division rounds correctly.
        out.num = (double)m / pow10[frac];
        if (neg) out.num = -out.num;
    } else {
        out.num = PyOS_string_to_double(std::string(s_.substr(start, i_ - start)).c_str(), nullptr, nullptr);
        if (PyErr_Occurred()) {
            PyErr_Clear();
            throw Bail{"unusual number"};
        }
    }
}

void Lexer::name(Val& out) {
    out.kind = Val::Name;
    out.str.clear();
    size_t n = s_.size();
    for (i_++; i_ < n;) {
        char c = s_[i_];
        if (c == '#') {
            int v = 0, k = 0;
            for (i_++; i_ < n && k < 2 && hex(s_[i_]) >= 0; i_++, k++) v = v * 16 + hex(s_[i_]);
            if (k) out.str += (char)v;
        } else if (is(c, DELIM)) {
            break;
        } else {
            out.str += c;
            i_++;
        }
    }
}

void Lexer::string(Val& out) {
    out.kind = Val::Bytes;
    out.str.clear();
    size_t n = s_.size();
    int depth = 1;
    for (i_++; i_ < n;) {
        char c = s_[i_++];
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            if (!--depth) return;
        } else if (c == '\\') {
            if (i_ >= n) break;
            c = s_[i_];
            if (c >= '0' && c <= '7') {
                int v = 0;
                for (int k = 0; i_ < n && k < 3 && s_[i_] >= '0' && s_[i_] <= '7'; k++) v = v * 8 + (s_[i_++] - '0');
                if (v > 255) throw Bail{"octal escape out of range"};
                out.str += (char)v;
                continue;
            }
            i_++;
            switch (c) {
                case 'b': out.str += '\b'; break;
                case 't': out.str += '\t'; break;
                case 'n': out.str += '\n'; break;
                case 'f': out.str += '\f'; break;
                case 'r': out.str += '\r'; break;
                case '(': case ')': case '\\': out.str += c; break;
                case '\r': if (i_ < n && s_[i_] == '\n') i_++; break;
                default: break;  // pdfminer drops the escaped character as well
            }
            continue;
        }
        out.str += c;
    }
    throw Bail{"string runs past its stream"};
}

void Lexer::hex_string(Val& out) {
    out.kind = Val::Bytes;
    out.str.clear();
    size_t n = s_.size();
    int high = -1;
    for (; i_ < n; i_++) {
        int h = hex(s_[i_]);
        if (h < 0) {
            if (is(s_[i_], SPACE)) continue;
            if (high >= 0) out.str += (char)high;  // an odd last digit counts as a whole byte
            return;
        }
        if (high < 0) high = h;
        else { out.str += (char)(high * 16 + h); high = -1; }
    }
    throw Bail{"hex string runs past its stream"};
}

bool Lexer::token(Val& out, int& punct) {
    punct = NONE;
    for (;;) {
        if (i_ >= s_.size()) {
            if (stream_ >= streams_.size()) return false;
            s_ = streams_[stream_++];
            i_ = 0;
            continue;
        }
        char c = s_[i_];
        if (is(c, SPACE) || c == 0) { i_++; continue; }
        start_ = i_;
        if (is(c, DIGIT) || c == '-' || c == '+' || c == '.') {
            number(out);
            if (out.kind == Val::Keyword) continue;
            return true;
        }
        if (is(c, ALPHA)) {
            size_t a = i_++;
            while (i_ < s_.size() && !is(s_[i_], DELIM)) i_++;
            std::string_view w = s_.substr(a, i_ - a);
            if (w == "true" || w == "false") {
                out.kind = Val::Bool;
                out.num = w == "true";
            } else {
                out.kind = Val::Keyword;
                out.str.assign(w);
            }
            return true;
        }
        switch (c) {
            case '%': while (i_ < s_.size() && s_[i_] != '\r' && s_[i_] != '\n') i_++; continue;
            case '/': name(out); return true;
            case '(': string(out); return true;
            case '<':
                if (++i_ >= s_.size()) throw Bail{"stream ends inside a token"};
                if (s_[i_] == '<') { i_++; punct = DICT_OPEN; return true; }
                hex_string(out);
                return true;
            case '>':
                if (++i_ < s_.size() && s_[i_] == '>') { i_++; punct = DICT_CLOSE; return true; }
                continue;
            case '[': i_++; punct = ARR_OPEN; return true;
            case ']': i_++; punct = ARR_CLOSE; return true;
            case '{': i_++; punct = PROC_OPEN; return true;
            case '}': i_++; punct = PROC_CLOSE; return true;
            default:
                i_++;
                out.kind = Val::Keyword;
                out.str.assign(1, c);
                return true;
        }
    }
}

bool Lexer::token_at(size_t pos, Val& out, const char*& punct, size_t& start, size_t& end) {
    static const char* const text[] = {nullptr, "[", "]", "<<", ">>", "{", "}"};
    s_ = streams_[0];
    stream_ = 1;
    i_ = pos;
    int p;
    if (!token(out, p) || i_ >= s_.size()) return false;
    punct = text[p];
    start = start_;
    end = i_;
    return true;
}

// Fills `out` until the bracket that matches `open`. A closing bracket of another
// type is ignored, which is what pdfminer does outside strict mode.
bool Lexer::compound(Val& out, int open, int depth) {
    // This function calls itself, so a file of nothing but "[" could use up the C stack
    if (depth > 100) throw Bail{"deeply nested array or dictionary"};
    out.kind = open == DICT_OPEN ? Val::Dict : Val::Array;
    out.str.clear();
    out.items.clear();
    for (;;) {
        Val v;
        int p;
        if (!token(v, p)) return false;
        if (p == NONE) {
            if (v.kind == Val::Keyword) throw Bail{"operator inside an array or dictionary"};
            out.items.push_back(std::move(v));
        } else if (p == ARR_OPEN || p == DICT_OPEN) {
            if (!compound(v, p, depth + 1)) return false;
            out.items.push_back(std::move(v));
        } else if (p == PROC_OPEN) {
            throw Bail{"procedure"};
        } else if (p == open + 1) {
            if (open == DICT_OPEN && out.items.size() % 2) throw Bail{"odd dictionary"};
            return true;
        }
    }
}

// "BI <key value ...> ID <raw bytes> EI". The raw bytes can contain anything, so the
// end is found the way pdfminer finds it: the marker followed by a whitespace byte.
bool Lexer::inline_image(Val& out) {
    std::vector<Val> items;
    size_t stream = stream_;
    for (;;) {
        Val v;
        int p;
        if (!token(v, p)) return false;
        if (p == ARR_OPEN || p == DICT_OPEN) {
            if (!compound(v, p)) return false;
        } else if (p != NONE) {
            continue;
        } else if (v.kind == Val::Keyword) {
            if (v.str != "ID") throw Bail{"operator inside an inline image"};
            break;
        }
        items.push_back(std::move(v));
    }
    if (items.size() % 2 || stream != stream_) throw Bail{"odd inline image"};

    std::string_view end = "EI";
    for (size_t k = 0; k < items.size(); k += 2) {
        if (items[k].kind != Val::Name) throw Bail{"odd inline image"};
        if (items[k].str != "F") continue;
        const Val* f = &items[k + 1];
        if (f->kind == Val::Array && !f->items.empty()) f = &f->items[0];
        if (f->kind != Val::Name) throw Bail{"odd inline image"};
        end = f->str == "A85" || f->str == "ASCII85Decode" ? "~>" : "EI";
    }
    size_t start = i_ + 1, j = start, matched = 0;  // i_ is just past "ID"; skip one byte
    while (matched <= end.size()) {
        if (j >= s_.size()) throw Bail{"unterminated inline image"};
        char c = s_[j++];
        if (matched == 0) matched = c == end[0];
        else if (matched < end.size() ? c == end[matched] : is(c, SPACE)) matched++;
        else matched = 0;
    }
    i_ = j;
    std::string_view data = s_.substr(start, j - start - (end.size() + 1));
    // pdfminer strips the last line break with a regular expression ending in "$", which
    // also matches just before a final "\n". Two breaks in a row can therefore both go.
    auto ends = [&](std::string_view t) { return data.size() >= t.size() && data.substr(data.size() - t.size()) == t; };
    if (ends("\r\n")) {
        data.remove_suffix(2);
    } else if (ends("\r")) {
        data.remove_suffix(1);
    } else if (ends("\n")) {
        data.remove_suffix(1);
        if (ends("\r\n")) data.remove_suffix(2);
        else if (ends("\n")) data.remove_suffix(1);
    }
    out.kind = Val::InlineImage;
    out.str.assign(data);
    if (end == "EI") pending_ei_ = true;
    else out.str += end;  // the decoder needs its own end marker
    out.items = std::move(items);
    return true;
}

bool Lexer::next(Val& out) {
    if (pending_ei_) {
        pending_ei_ = false;
        out.kind = Val::Keyword;
        out.str = "EI";
        return true;
    }
    for (;;) {
        int p;
        if (!token(out, p)) return false;
        if (p == NONE) {
            if (out.kind != Val::Keyword) return true;
            if (out.str == "BI") return inline_image(out);
            if (out.str == "ID") continue;  // no matching BI: pdfminer ignores it
            return true;
        }
        if (p == PROC_OPEN) throw Bail{"procedure"};
        if (p == ARR_OPEN || p == DICT_OPEN) return compound(out, p);
    }
}

}  // namespace speedshim
