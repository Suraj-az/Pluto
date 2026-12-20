// Strict JSON grammar for the text editor. Copy tokens verbatim, including
// escapes, duplicate names and numbers that cannot round-trip through double.
#pragma once
#include "edit/edit_doc.h"
#include <algorithm>
#include <string_view>

namespace glimpse::edit::doc {

struct JsonReview {
    enum Mode { Validate, FormatLines, Compact };
    Mode mode;
    std::wstring output, error;
    TPos where{};
    size_t tokens = 0, lines = 1;
    bool changed = false;
    explicit JsonReview(Mode m) : mode(m) {}
};

class JsonReader {
    using View = std::wstring_view;
    static constexpr size_t kOutputLimit = 8u << 20;
    View in_;
    JsonReview& r_;
    Job& job_;
    size_t pos_ = 0;

    wchar_t Peek() const { return pos_ == in_.size() ? 0 : in_[pos_]; }
    static bool Digit(wchar_t c) { return c >= L'0' && c <= L'9'; }
    static bool Hex(wchar_t c) { return Digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
    bool Fail(const wchar_t* message) {
        r_.error = message;
        size_t start = 0;
        for (size_t i = 0; i < pos_; ++i)
            if (in_[i] == L'\n') { ++r_.where.line; start = i + 1; }
        r_.where.col = int(pos_ - start);
        return false;
    }
    bool Skip() {
        while (Peek() == L' ' || Peek() == L'\t' || Peek() == L'\r' || Peek() == L'\n') {
            if (!(pos_ & 16383) && job_.Cancelled()) return false;
            ++pos_;
        }
        return true;
    }
    bool Emit(size_t start) {
        if (++r_.tokens > 500000) return Fail(L"The review limit is 500,000 tokens.");
        if (r_.mode != JsonReview::Validate) {
            if (r_.output.size() + pos_ - start > kOutputLimit) return Fail(L"Formatted text is too large to preview.");
            r_.output.append(in_.substr(start, pos_ - start));
        }
        return true;
    }
    bool Punctuation() {
        const auto start = pos_++;
        return Emit(start);
    }
    bool Indent(int depth) {
        if (r_.mode != JsonReview::FormatLines) return true;
        if (++r_.lines > 100000 || r_.output.size() + 1 + 2 * depth > kOutputLimit)
            return Fail(L"Formatted text is too large to preview.");
        r_.output += L'\n';
        r_.output.append(2 * depth, L' ');
        return true;
    }
    bool String() {
        size_t start = pos_++;
        while (pos_ < in_.size()) {
            if (!(pos_ & 16383) && job_.Cancelled()) return false;
            wchar_t c = Peek();
            if (c == L'"') { ++pos_; return Emit(start); }
            if (c < 32) return Fail(L"Escape this control character.");
            if (c == L'\\') {
                ++pos_;
                if (Peek() == L'u') {
                    ++pos_;
                    for (int k = 0; k < 4; ++k) {
                        if (!Hex(Peek())) return Fail(L"Expected four hexadecimal digits after \\u.");
                        ++pos_;
                    }
                } else if (Peek() && wcschr(L"\"\\/bfnrt", Peek())) ++pos_;
                else return Fail(L"Unknown escape sequence.");
            } else if (IS_HIGH_SURROGATE(c)) {
                if (pos_ + 1 == in_.size() || !IS_LOW_SURROGATE(in_[pos_ + 1])) return Fail(L"Incomplete Unicode character.");
                pos_ += 2;
            } else if (IS_LOW_SURROGATE(c)) return Fail(L"Incomplete Unicode character.");
            else ++pos_;
        }
        return Fail(L"Expected a closing quote.");
    }
    bool Number() {
        size_t start = pos_;
        if (Peek() == L'-') ++pos_;
        if (!Digit(Peek())) return Fail(L"Expected a digit.");
        if (Peek() == L'0') {
            ++pos_;
            if (Digit(Peek())) return Fail(L"Remove the leading zero.");
        } else while (Digit(Peek())) ++pos_;
        if (Peek() == L'.') {
            ++pos_;
            if (!Digit(Peek())) return Fail(L"Expected a digit after the decimal point.");
            while (Digit(Peek())) ++pos_;
        }
        if (Peek() == L'e' || Peek() == L'E') {
            ++pos_;
            if (Peek() == L'+' || Peek() == L'-') ++pos_;
            if (!Digit(Peek())) return Fail(L"Expected an exponent.");
            while (Digit(Peek())) ++pos_;
        }
        return Emit(start);
    }
    bool Value(int depth) {
        if (job_.Cancelled() || !Skip()) return false;
        auto c = Peek();
        if (c == L'"') return String();
        if (c == L'-' || Digit(c)) return Number();
        if (c == L'[' || c == L'{') {
            if (depth >= 128) return Fail(L"The review limit is 128 nested arrays or objects.");
            const bool object = c == L'{';
            const auto end = object ? L'}' : L']';
            if (!Punctuation() || !Skip()) return false;
            if (Peek() == end) return Punctuation();
            for (;;) {
                if (!Indent(depth + 1)) return false;
                if (object) {
                    if (Peek() != L'"') return Fail(L"Expected a property name in double quotes.");
                    if (!String() || !Skip()) return false;
                    if (Peek() != L':') return Fail(L"Expected a colon after the property name.");
                    if (!Punctuation()) return false;
                    if (r_.mode == JsonReview::FormatLines) r_.output += L' ';
                }
                if (!Value(depth + 1) || !Skip()) return false;
                if (Peek() == end) return Indent(depth) && Punctuation();
                if (Peek() != L',') return Fail(object ? L"Expected a comma or }." : L"Expected a comma or ].");
                const auto comma = pos_;
                if (!Punctuation() || !Skip()) return false;
                if (Peek() == end) { pos_ = comma; return Fail(L"Remove the trailing comma."); }
            }
        }
        if (c == L't' || c == L'f' || c == L'n') {
            const auto start = pos_;
            for (auto ch : View(c == L't' ? L"true" : c == L'f' ? L"false" : L"null")) {
                if (Peek() != ch) return Fail(L"Expected true, false or null.");
                ++pos_;
            }
            return Emit(start);
        }
        return Fail(L"Expected a JSON value.");
    }
public:
    JsonReader(View in, JsonReview& result, Job& job) : in_(in), r_(result), job_(job) {}
    bool Run() {
        if (!Value(0) || !Skip()) return false;
        if (pos_ != in_.size()) return Fail(L"Unexpected text after the JSON value.");
        if (r_.mode != JsonReview::Validate) {
            if (!in_.empty() && in_.back() == L'\n') { r_.output += L'\n'; ++r_.lines; }
            r_.changed = in_ != r_.output;
        }
        return true;
    }
};

} // namespace glimpse::edit::doc
