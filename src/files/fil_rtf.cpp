// Pluto "files" module - rich text (RTF) as plain blocks for the reading view: paragraphs, headings and tables.
// Our own reader rather than Windows' rich edit control: nothing embedded in the file (objects, fonts, pictures, links) is ever
// loaded, and a damaged file can only end the text early.
#include "fil_doc.h"

namespace glimpse::fil::doc {
namespace {

int CharsetCodePage(int cs) {
    switch (cs) {
    case 77: return 10000;
    case 128: return 932;
    case 129: return 949;
    case 130: return 1361;
    case 134: return 936;
    case 136: return 950;
    case 161: return 1253;
    case 162: return 1254;
    case 163: return 1258;
    case 177: return 1255;
    case 178: return 1256;
    case 186: return 1257;
    case 204: return 1251;
    case 222: return 874;
    case 238: return 1250;
    case 255: return 437;
    case 0: return 1252;
    default: return 0;   // 1 = "default": the document's code page
    }
}

class Reader {
public:
    Reader(const std::string& s, Doc& d, const Stop& stop) : s_(s), d_(d), stop_(stop) {}

    void Run() {
        const size_t n = s_.size();
        stack_.push_back({});
        while (p_ < n && !d_.truncated) {
            if ((++steps_ & 0xFFFF) == 0 && stop_ && stop_()) return;
            const char c = s_[p_];
            if (c == '{') {
                Flush();
                if (stack_.size() > 2000) return;
                stack_.push_back(stack_.back());
                stack_.back().first = true;
                ++p_;
            } else if (c == '}') {
                Flush();
                if (Cur().dest == Dest::Fonts) font_ = -1;
                if (Cur().dest == Dest::Style && stack_.size() > 1 && stack_[stack_.size() - 2].dest == Dest::Styles) style_ = 0;
                if (stack_.size() > 1) stack_.pop_back();
                ++p_;
            } else if (c == '\\') {
                Control();
            } else if (c == '\r' || c == '\n') {
                ++p_;
            } else {
                Cur().first = false;
                Byte(uint8_t(c));
                ++p_;
            }
        }
        Flush();
        EndParagraph(false);
        EndTable();
    }

private:
    enum class Dest : uint8_t { Body, Fonts, Styles, Style, Skip };
    struct State {
        Dest dest = Dest::Body;
        bool first = false;      // nothing but the opening brace so far
        bool hidden = false;
        int cp = 0;              // of the font in use; 0 = the document's
        bool symbol = false;     // Symbol / Wingdings: its bytes aren't letters
        int uc = 1;
    };
    struct Font { int id, cp; bool symbol; };
    State& Cur() { return stack_.back(); }

    void Byte(uint8_t b) {
        if (skip_ > 0) { --skip_; return; }
        const State& s = Cur();
        if (s.dest != Dest::Body || s.hidden) return;
        if (s.symbol && b >= 0x80) {
            Flush();
            if (b == 0xB7 || b == 0xA7 || b == 0xA8 || b == 0xD8 || b == 0xFC) para_ += L'\x2022';
            return;
        }
        bytes_ += char(b);
    }
    void Wide(wchar_t c) {
        const State& s = Cur();
        if (s.dest != Dest::Body || s.hidden) return;
        Flush();
        if (s.symbol && c >= 0xF000 && c <= 0xF0FF) c = L'\x2022';
        para_ += c;
    }
    // Bytes of one code page belong together: a double-byte character arrives as two.
    void Flush() {
        if (bytes_.empty()) return;
        UINT cp = UINT(Cur().cp ? Cur().cp : cp_);
        int n = MultiByteToWideChar(cp, 0, bytes_.data(), int(bytes_.size()), nullptr, 0);
        if (n <= 0) n = MultiByteToWideChar(cp = 1252, 0, bytes_.data(), int(bytes_.size()), nullptr, 0);
        const size_t at = para_.size();
        para_.resize(at + size_t(std::max(n, 0)));
        if (n > 0) MultiByteToWideChar(cp, 0, bytes_.data(), int(bytes_.size()), para_.data() + at, n);
        bytes_.clear();
        if (para_.size() > kMaxChars) EndParagraph(true);
    }

    void EndParagraph(bool) {
        Flush();
        std::wstring t;
        t.swap(para_);
        if (inTable_) {
            if (!cell_.empty() && !t.empty()) cell_ += L' ';
            cell_ += t;
            return;
        }
        if (t.empty()) return;
        EndTable();
        d_.AddW(level_ == 0 ? Block::Heading : level_ > 0 && level_ < 9 ? Block::Sub : Block::Para, std::move(t));
    }
    void EndCell() {
        Flush();
        inTable_ = true;
        EndParagraph(false);
        if (int(row_.size()) < kMaxCols) row_.push_back(std::move(cell_));
        cell_.clear();
    }
    void EndRow() {
        if (!row_.empty() && int(table_.rows.size()) < kMaxRows) {
            table_.cols = std::max(table_.cols, row_.size());
            table_.rows.push_back(std::move(row_));
        }
        row_.clear();
    }
    void EndTable() {
        if (!row_.empty()) EndRow();
        if (table_.rows.empty()) return;
        Table t;
        std::swap(t, table_);
        d_.AddTable(std::move(t));
    }

    void Control() {
        const size_t n = s_.size();
        if (++p_ >= n) return;
        const char c = s_[p_];
        const bool first = Cur().first;
        if (!isalpha(uint8_t(c))) {
            ++p_;
            if (c == '\'') {
                auto hex = [](char h) { return h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1; };
                const int a = p_ < n ? hex(s_[p_]) : -1, b = p_ + 1 < n ? hex(s_[p_ + 1]) : -1;
                if (a < 0 || b < 0) return;
                p_ += 2;
                Byte(uint8_t(a << 4 | b));
            } else if (c == '*') {
                if (first) star_ = true;
                return;                 // the word that follows decides
            } else if (skip_ > 0) {
                --skip_;
            } else if (c == '~') Wide(L'\xA0');
            else if (c == '_') Wide(L'\x2011');
            else if (c == '\\' || c == '{' || c == '}') Byte(uint8_t(c));
            else if (c == '\r' || c == '\n') Paragraph();
            star_ = false;
            Cur().first = false;
            return;
        }
        const size_t w0 = p_;
        while (p_ < n && isalpha(uint8_t(s_[p_])) && p_ - w0 < 40) ++p_;
        const std::string_view w = std::string_view(s_).substr(w0, p_ - w0);
        bool neg = false, has = false;
        int64_t v = 0;
        if (p_ < n && s_[p_] == '-') { neg = true; ++p_; }
        while (p_ < n && isdigit(uint8_t(s_[p_]))) { has = true; if (v < 100000000) v = v * 10 + (s_[p_] - '0'); ++p_; }
        if (neg) v = -v;
        if (p_ < n && s_[p_] == ' ') ++p_;
        const bool star = std::exchange(star_, false);
        Cur().first = false;
        Word(w, has, int(v), first, star);
    }

    void Paragraph() {
        if (Cur().dest != Dest::Body) return;
        EndParagraph(false);
    }

    void Word(std::string_view w, bool has, int v, bool first, bool star) {
        State& s = Cur();
        if (w == "bin") {   // raw bytes follow
            p_ += std::min<size_t>(size_t(std::max(v, 0)), s_.size() - p_);
            return;
        }
        if (first && s.dest != Dest::Skip) {
            static const char* const skip[] = {"colortbl", "info", "pict", "header", "headerl", "headerr", "headerf", "footer", "footerl",
                "footerr", "footerf", "footnote", "annotation", "fldinst", "filetbl", "xe", "tc", "rxe", "nonshppict", "objdata", "template",
                "themedata", "colorschememapping", "latentstyles", "datastore", "listtable", "listoverridetable", "revtbl", "rsidtbl", "generator"};
            for (auto* k : skip) if (w == k) { s.dest = Dest::Skip; return; }
            if (w == "fonttbl") { s.dest = Dest::Fonts; return; }
            if (w == "stylesheet") { s.dest = Dest::Styles; return; }
            if (star && w != "shpinst" && w != "shptxt" && s.dest != Dest::Styles && s.dest != Dest::Fonts) { s.dest = Dest::Skip; return; }
        }
        if (s.dest == Dest::Skip) return;
        if (s.dest == Dest::Fonts) {
            if (w == "f") { font_ = v; if (fonts_.size() < 4096) fonts_.push_back({v, 0, false}); }
            else if (w == "fcharset" && font_ >= 0 && !fonts_.empty()) { fonts_.back().cp = CharsetCodePage(v); fonts_.back().symbol = v == 2; }
            else if (w == "cpg" && !fonts_.empty() && v > 0) fonts_.back().cp = v;
            return;
        }
        if (s.dest == Dest::Styles || s.dest == Dest::Style) {
            s.dest = Dest::Style;
            if (w == "s") style_ = v;
            else if (w == "outlinelevel" && levels_.size() < 512) levels_.push_back({style_, v});
            return;
        }
        if (w == "u") {
            Wide(wchar_t(uint16_t(v)));
            skip_ = s.uc;
            return;
        }
        if (skip_ > 0) { --skip_; return; }
        if (w == "par" || w == "sect" || w == "page") Paragraph();
        else if (w == "line") Wide(L'\n');
        else if (w == "tab") Wide(L'\t');
        else if (w == "cell" || w == "nestcell") EndCell();
        else if (w == "row" || w == "nestrow") { if (s.dest == Dest::Body) EndRow(); }
        else if (w == "intbl") { inTable_ = true; }
        else if (w == "pard") {
            Flush();
            level_ = -1;
            if (inTable_ && cell_.empty() && para_.empty()) inTable_ = false;
        }
        else if (w == "trowd") { inTable_ = true; }
        else if (w == "s") { level_ = -1; for (auto& l : levels_) if (l.first == v) level_ = l.second; }
        else if (w == "outlinelevel") level_ = v;
        else if (w == "uc") s.uc = std::clamp(v, 0, 16);
        else if (w == "f") {
            Flush();
            s.cp = 0; s.symbol = false;
            for (auto& f : fonts_) if (f.id == v) { s.cp = f.cp; s.symbol = f.symbol; }
        }
        else if (w == "plain") { Flush(); s.hidden = false; s.cp = 0; s.symbol = false; }
        else if (w == "v") { Flush(); s.hidden = !has || v; }
        else if (w == "deleted") { Flush(); s.hidden = !has || v; }
        else if (w == "ansicpg") { if (v > 0) cp_ = v == 65001 || IsValidCodePage(UINT(v)) ? v : 1252; }
        else if (w == "mac") cp_ = 10000;
        else if (w == "pc") cp_ = 437;
        else if (w == "pca") cp_ = 850;
        else if (w == "emdash") Wide(L'\x2014');
        else if (w == "endash") Wide(L'\x2013');
        else if (w == "bullet") Wide(L'\x2022');
        else if (w == "lquote") Wide(L'\x2018');
        else if (w == "rquote") Wide(L'\x2019');
        else if (w == "ldblquote") Wide(L'\x201C');
        else if (w == "rdblquote") Wide(L'\x201D');
        else if (w == "emspace" || w == "enspace" || w == "qmspace") Wide(L' ');
    }

    const std::string& s_;
    Doc& d_;
    const Stop& stop_;
    size_t p_ = 0;
    uint32_t steps_ = 0;
    std::vector<State> stack_;
    std::vector<Font> fonts_;
    std::vector<std::pair<int, int>> levels_;   // style -> outline level
    int font_ = -1, style_ = 0, cp_ = 1252, level_ = -1, skip_ = 0;
    bool star_ = false, inTable_ = false;
    std::string bytes_;
    std::wstring para_, cell_;
    std::vector<std::wstring> row_;
    Table table_;
};

} // namespace

bool ReadAll(const std::wstring& path, size_t cap, std::string& out, bool* more) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE;
    const size_t want = ok ? size_t(std::min<uint64_t>(uint64_t(size.QuadPart), cap)) : 0;
    out.resize(want);
    size_t at = 0;
    while (ok && at < want) {
        DWORD got = 0;
        ok = ReadFile(h, out.data() + at, DWORD(std::min<size_t>(want - at, 1u << 20)), &got, nullptr) != FALSE;
        if (!got) break;
        at += got;
    }
    out.resize(at);
    if (more) *more = uint64_t(size.QuadPart) > cap;
    CloseHandle(h);
    return ok;
}

void ParseRtf(const std::string& rtf, Doc& d, const Stop& stop) { Reader(rtf, d, stop).Run(); }

bool ReadRtf(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop) {
    std::string s;
    bool more = false;
    if (!ReadAll(path, 64u << 20, s, &more)) { err = L"couldn't read the file"; return false; }
    size_t p = s.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (p < s.size() && isspace(uint8_t(s[p]))) ++p;
    if (s.compare(p, 5, "{\\rtf") != 0) { err = L"not an RTF file"; return false; }
    ParseRtf(s, d, stop);
    d.status = L"Rich text";
    d.truncated |= more;
    if (d.blocks.empty()) d.AddW(Block::Para, L"This document has no text.");
    return true;
}

} // namespace glimpse::fil::doc
