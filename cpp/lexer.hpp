// Tokenizer for PDF content streams, following pdfminer.psparser's rules exactly,
// including the places where those rules are looser than the PDF specification.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "num.hpp"

namespace speedshim {

struct Val {
    enum Kind { Int, Float, Bool, Bytes, Name, Array, Dict, Keyword, InlineImage } kind = Int;
    double num = 0;
    std::string str;         // Bytes, Name, Keyword, or the InlineImage's data
    std::vector<Val> items;  // Array, or Dict and InlineImage as key, value, key, value...

    bool is_number() const { return kind <= Bool; }
};

// Reads the content streams of one page as a single run of top-level objects.
class Lexer {
public:
    explicit Lexer(const std::vector<std::string_view>& streams) : streams_(streams) {}
    // One token of the first stream from `pos`, for a caller that reads a buffer piece
    // by piece. Returns false if the token could continue past the end of the buffer.
    // `punct` is the bracket's text, or null when `out` holds the token.
    bool token_at(size_t pos, Val& out, const char*& punct, size_t& start, size_t& end);
    // Next top-level object. Returns false at the end of the last stream.
    bool next(Val& out);

private:
    bool token(Val& out, int& punct);
    bool compound(Val& out, int open, int depth = 0);
    void number(Val& out);
    void name(Val& out);
    void string(Val& out);
    void hex_string(Val& out);
    bool inline_image(Val& out);

    const std::vector<std::string_view>& streams_;
    size_t stream_ = 0, i_ = 0, start_ = 0;
    std::string_view s_;
    bool pending_ei_ = false;
};

}  // namespace speedshim
