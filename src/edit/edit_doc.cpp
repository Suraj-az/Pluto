// Pluto - Quick Edit document editors: text file I/O, TextField, TextArea (see edit_doc.h).
#include "edit/edit_doc.h"
#include "core/menu.h"
#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <windowsx.h>

namespace glimpse::edit::doc {

// ============================================================================ helpers
const wchar_t* EncName(Enc e) {
    switch (e) {
    case Enc::Utf8: return L"UTF-8";
    case Enc::Utf8Bom: return L"UTF-8 with BOM";
    case Enc::Utf16LE: return L"UTF-16 LE";
    case Enc::Utf16BE: return L"UTF-16 BE";
    case Enc::Ansi: return L"ANSI";
    }
    return L"";
}

UINT EditMenu(HWND owner, bool canCopy, bool canChange) {
    Menu m;
    m.Add('X', L"Cut", L"Ctrl+X", canCopy && canChange);
    m.Add('C', L"Copy", L"Ctrl+C", canCopy);
    m.Add('V', L"Paste", L"Ctrl+V", canChange);
    m.Separator();
    m.Add('A', L"Select all", L"Ctrl+A");
    POINT at;
    GetCursorPos(&at);
    return m.Show(owner, at);
}

wchar_t Fold(wchar_t c) {
    static wchar_t* table = [] {
        auto* t = new wchar_t[65536];
        for (int i = 0; i < 65536; ++i) t[i] = (wchar_t)i;
        CharLowerBuffW(t + 1, 65535);
        return t;
    }();
    return table[(uint16_t)c];
}

bool IsWordChar(wchar_t c) { return c == L'_' || iswalnum(c) != 0; }

// Tests (PLUTO_TEST_CLIPBOARD) copy and paste inside the process: the user's clipboard stays as it is.
static std::wstring* TestClipboard() {
    static std::wstring s;
    static const bool on = GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD", nullptr, 0) > 0;
    return on ? &s : nullptr;
}

bool CopyToClipboard(HWND owner, const std::wstring& text) {
    if (auto* t = TestClipboard()) {
        if (GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD_FAIL", nullptr, 0)) return false;
        *t = text;
        return true;
    }
    // CF_UNICODETEXT wants CRLF line breaks
    std::wstring t;
    t.reserve(text.size() + text.size() / 32);
    for (wchar_t c : text) { if (c == L'\n') t += L'\r'; t += c; }
    size_t bytes = (t.size() + 1) * sizeof(wchar_t);
    // Allocate the complete replacement before disturbing the clipboard.
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return false;
    void* data = GlobalLock(g);
    if (!data) { GlobalFree(g); return false; }
    memcpy(data, t.c_str(), bytes);
    GlobalUnlock(g);
    if (!OpenClipboard(owner)) { GlobalFree(g); return false; }
    bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, g) != nullptr;
    CloseClipboard();
    if (!ok) GlobalFree(g);
    return ok;
}

std::wstring ClipboardText(HWND owner) {
    if (auto* t = TestClipboard()) return *t;
    std::wstring out;
    if (!OpenClipboard(owner)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = (const wchar_t*)GlobalLock(h)) { out = p; GlobalUnlock(h); }
    }
    CloseClipboard();
    std::wstring t;
    t.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] == L'\r') { t += L'\n'; if (i + 1 < out.size() && out[i + 1] == L'\n') ++i; }
        else t += out[i];
    }
    return t;
}

// ============================================================================ text files
bool ReadTextFile(const std::wstring& path, TextFile& out, std::wstring& err, uint64_t limit) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = SysErrorText(GetLastError()); return false; }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || uint64_t(sz.QuadPart) > limit) {
        CloseHandle(f); err = Format(L"the complete file could not be loaded (limit %llu MB)", limit >> 20); return false;
    }
    std::string b((size_t)sz.QuadPart, '\0');
    DWORD got = 0;
    size_t pos = 0;
    while (pos < b.size()) {
        DWORD want = (DWORD)std::min<size_t>(b.size() - pos, 64u << 20);
        if (!ReadFile(f, b.data() + pos, want, &got, nullptr) || !got) break;
        pos += got;
    }
    CloseHandle(f);
    if (pos != b.size()) { err = L"the complete file could not be read"; return false; }
    out.bytes = b.size();
    std::wstring w;
    auto utf16 = [&](size_t start, bool be) {
        out.layout.bomless16 = start == 0;
        size_t n = (b.size() - start) / 2;
        w.resize(n);
        for (size_t i = 0; i < n; ++i) {
            unsigned char lo = (unsigned char)b[start + i * 2 + (be ? 1 : 0)], hi = (unsigned char)b[start + i * 2 + (be ? 0 : 1)];
            w[i] = wchar_t(lo | (hi << 8));
        }
    };
    if (b.size() >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) {
        if (b.size() > 3 && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b.data() + 3, int(b.size()-3), nullptr, 0)) {
            err = L"invalid UTF-8 after the byte order mark"; return false;
        }
        out.enc = Enc::Utf8Bom;
        w = Utf8ToWide(b.data() + 3, b.size() - 3);
    } else if (b.size() >= 2 && (unsigned char)b[0] == 0xFF && (unsigned char)b[1] == 0xFE) {
        out.enc = Enc::Utf16LE; utf16(2, false);
    } else if (b.size() >= 2 && (unsigned char)b[0] == 0xFE && (unsigned char)b[1] == 0xFF) {
        out.enc = Enc::Utf16BE; utf16(2, true);
    } else {
        // NUL bytes: UTF-16 without a BOM (every other byte zero), otherwise binary.
        size_t zeroEven = 0, zeroOdd = 0, sample = std::min<size_t>(b.size(), 1 << 16);
        for (size_t i = 0; i < sample; ++i) if (!b[i]) ++(i & 1 ? zeroOdd : zeroEven);
        if (zeroEven + zeroOdd) {
            if (zeroOdd > sample / 4 && zeroEven <= sample / 64) { out.enc = Enc::Utf16LE; utf16(0, false); }
            else if (zeroEven > sample / 4 && zeroOdd <= sample / 64) { out.enc = Enc::Utf16BE; utf16(0, true); }
            else { err = L"this looks like a binary file"; return false; }
        } else if (b.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b.data(), (int)std::min<size_t>(b.size(), INT_MAX), nullptr, 0) > 0) {
            out.enc = Enc::Utf8;
            w = Utf8ToWide(b.data(), b.size());
        } else {
            out.enc = Enc::Ansi;
            int n = MultiByteToWideChar(AnsiCodePage(), 0, b.data(), (int)b.size(), nullptr, 0);
            if (!n) { err = L"could not decode the file using the Windows code page"; return false; }
            w.resize(n);
            MultiByteToWideChar(AnsiCodePage(), 0, b.data(), (int)b.size(), w.data(), n);
        }
    }
    if ((out.enc == Enc::Utf16BE || out.enc == Enc::Utf16LE) && b.size() % 2) {
        err = L"incomplete UTF-16 character"; return false;
    }
    std::string().swap(b);
    // line endings: count, then normalize to '\n'
    size_t crlf = 0, lf = 0, cr = 0;
    size_t breaks = 0;
    auto remember = [&](char kind) {
        auto& layout = out.layout;
        if (!breaks) layout.first = kind;
        if (kind != layout.first && layout.mixed.empty()) layout.mixed.assign(breaks, layout.first);
        if (!layout.mixed.empty()) layout.mixed.push_back(kind);
        ++breaks;
    };
    std::wstring t;
    t.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        wchar_t c = w[i];
        if (c == L'\r') {
            if (i + 1 < w.size() && w[i + 1] == L'\n') { ++crlf; ++i; remember('W'); } else { ++cr; remember('M'); }
            t += L'\n';
        } else {
            if (c == L'\n') { ++lf; remember('U'); }
            t += c;
        }
    }
    out.crlf = crlf >= lf || (crlf == 0 && lf == 0);
    out.hadFinalNewline = !t.empty() && t.back() == L'\n';
    if (!out.layout.mixed.empty()) for (size_t a = 0;;) {
        const size_t b = std::min(t.find(L'\n', a), t.size());
        out.layout.lines.push_back(std::hash<std::wstring_view>{}(std::wstring_view(t).substr(a, b - a)));
        if (b == t.size()) break;
        a = b + 1;
    }
    out.text.swap(t);
    return true;
}

bool EncodeText(const std::wstring& lf, Enc enc, bool crlf, std::string& out, std::wstring& err) {
    std::wstring w;
    if (crlf) {
        w.reserve(lf.size() + lf.size() / 30);
        for (wchar_t c : lf) { if (c == L'\n') w += L'\r'; w += c; }
    }
    const std::wstring& s = crlf ? w : lf;
    out.clear();
    // Reject incomplete scalar values before any conversion can substitute a
    // replacement character, including when the requested target is UTF-8.
    for (size_t i = 0; i < s.size(); ++i) {
        if (IS_HIGH_SURROGATE(s[i])) {
            if (++i < s.size() && IS_LOW_SURROGATE(s[i])) continue;
        } else if (!IS_LOW_SURROGATE(s[i])) continue;
        err = L"an incomplete Unicode character cannot be saved";
        return false;
    }
    switch (enc) {
    case Enc::Utf8Bom: out = "\xEF\xBB\xBF"; [[fallthrough]];
    case Enc::Utf8: out += WideToUtf8(s); return true;
    case Enc::Utf16LE: case Enc::Utf16BE: {
        bool be = enc == Enc::Utf16BE;
        out.resize(2 + s.size() * 2);
        out[0] = be ? '\xFE' : '\xFF';
        out[1] = be ? '\xFF' : '\xFE';
        for (size_t i = 0; i < s.size(); ++i) {
            char lo = char(s[i] & 0xFF), hi = char(s[i] >> 8);
            out[2 + i * 2] = be ? hi : lo;
            out[3 + i * 2] = be ? lo : hi;
        }
        return true;
    }
    case Enc::Ansi: {
        if (s.empty()) return true;
        if (AnsiCodePage() == CP_UTF8) { out = WideToUtf8(s); return true; }
        BOOL lossy = FALSE;
        int n = WideCharToMultiByte(AnsiCodePage(), WC_NO_BEST_FIT_CHARS, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
        if (!n) { err = L"could not convert to the Windows code page"; return false; }
        out.resize(n);
        if (WideCharToMultiByte(AnsiCodePage(), WC_NO_BEST_FIT_CHARS, s.data(), (int)s.size(), out.data(), n, nullptr, &lossy) != n) {
            err = L"could not convert to the Windows code page";
            return false;
        }
        if (lossy) { err = L"some characters can't be stored as ANSI. Choose UTF-8"; return false; }
        return true;
    }
    }
    return false;
}

bool EncodeOriginal(const std::wstring& text, Enc enc, bool crlf, const TextLayout& layout,
                    bool keepEndings, std::string& out, std::wstring& err) {
    if (keepEndings && (!layout.mixed.empty() || layout.first == 'M')) {
        std::wstring physical;
        physical.reserve(text.size());
        size_t line = 0;
        for (wchar_t ch : text) {
            if (ch != L'\n') { physical += ch; continue; }
            char kind = line < layout.mixed.size() ? layout.mixed[line] : layout.mixed.empty() ? 'M' : crlf ? 'W' : 'U';
            if (kind != 'U') physical += L'\r';
            if (kind != 'M') physical += L'\n';
            ++line;
        }
        if (!layout.mixed.empty() && line != layout.mixed.size()) {
            err = L"the number of lines changed; choose a uniform line ending before saving"; return false;
        }
        if (!EncodeText(physical, enc, false, out, err)) return false;
    } else if (!EncodeText(text, enc, crlf, out, err)) return false;
    if (layout.bomless16 && (enc == Enc::Utf16LE || enc == Enc::Utf16BE)) out.erase(0, 2);
    return true;
}

bool BreaksMoved(const TextLayout& layout, const std::vector<std::wstring>& lines) {
    if (layout.mixed.empty()) return false;
    if (lines.size() != layout.lines.size()) return true;
    std::unordered_set<size_t> gone;   // lines that are no longer where they were
    std::vector<size_t> now(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        now[i] = std::hash<std::wstring_view>{}(lines[i]);
        if (now[i] != layout.lines[i]) gone.insert(layout.lines[i]);
    }
    for (size_t i = 0; i < lines.size(); ++i)
        if (now[i] != layout.lines[i] && !lines[i].empty() && gone.contains(now[i])) return true;
    return false;
}

bool WriteFileBytes(const std::wstring& path, const std::string& bytes, std::wstring& err) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = SysErrorText(GetLastError()); return false; }
    size_t pos = 0;
    bool ok = true;
    while (pos < bytes.size()) {
        DWORD n = 0, want = (DWORD)std::min<size_t>(bytes.size() - pos, 16u << 20);
        if (!WriteFile(f, bytes.data() + pos, want, &n, nullptr) || !n) { ok = false; break; }
        pos += n;
    }
    CloseHandle(f);
    if (!ok) err = L"writing failed (disk full?)";
    return ok;
}

// ============================================================================ TextField
void TextField::Insert(const std::wstring& s) {
    DeleteSel();
    std::wstring t;
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
        if (number && c == L',') c = L'.';
        if (c < 0x20 || (digitsOnly && !iswdigit(c)) || (number && !(c >= L'0' && c <= L'9') && c != L'.' && c != L'-')) continue;
        t += c;
    }
    if (text.size() + t.size() > maxLen) {
        t.resize(maxLen > text.size() ? maxLen - text.size() : 0);
        if (!t.empty() && IS_HIGH_SURROGATE(t.back())) t.pop_back();
        cut = true;
    }
    text.insert(caret, t);
    caret += t.size();
    anchor = caret;
}

bool TextField::DeleteSel() {
    if (!HasSel()) return false;
    size_t a = std::min(anchor, caret), b = std::max(anchor, caret);
    text.erase(a, b - a);
    caret = anchor = a;
    return true;
}

bool TextField::Key(UINT vk, bool ctrl, bool shift, HWND owner, bool* changed) {
    *changed = false;
    auto move = [&](size_t to) { caret = to; if (!shift) anchor = caret; };
    auto wordL = [&](size_t i) { while (i > 0 && !IsWordChar(text[i - 1])) --i; while (i > 0 && IsWordChar(text[i - 1])) --i; return i; };
    auto wordR = [&](size_t i) { while (i < text.size() && IsWordChar(text[i])) ++i; while (i < text.size() && !IsWordChar(text[i])) ++i; return i; };
    switch (vk) {
    case VK_LEFT: if (HasSel() && !shift) { move(std::min(anchor, caret)); return true; } move(ctrl ? wordL(caret) : PrevChar(text, caret)); return true;
    case VK_RIGHT: if (HasSel() && !shift) { move(std::max(anchor, caret)); return true; } move(ctrl ? wordR(caret) : NextChar(text, caret)); return true;
    case VK_HOME: move(0); return true;
    case VK_END: move(text.size()); return true;
    case VK_BACK:
        if (!DeleteSel() && caret > 0) { size_t to = ctrl ? wordL(caret) : PrevChar(text, caret); text.erase(to, caret - to); caret = anchor = to; }
        *changed = true; return true;
    case VK_DELETE:
        if (shift && HasSel() && !CopyToClipboard(owner, text.substr(std::min(anchor, caret),
            std::max(anchor, caret) - std::min(anchor, caret)))) return true;
        if (!DeleteSel() && caret < text.size()) { size_t to = ctrl ? wordR(caret) : NextChar(text, caret); text.erase(caret, to - caret); }
        *changed = true; return true;
    }
    if (ctrl) {
        size_t a = std::min(anchor, caret), b = std::max(anchor, caret);
        switch (vk) {
        case 'A': SelectAll(); return true;
        case 'C': if (HasSel()) CopyToClipboard(owner, text.substr(a, b - a)); return true;
        case 'X': if (HasSel() && CopyToClipboard(owner, text.substr(a, b - a))) { DeleteSel(); *changed = true; } return true;
        case 'V': Insert(ClipboardText(owner)); *changed = true; return true;
        }
    }
    return false;
}

bool TextField::Char(wchar_t ch, bool* changed) {
    *changed = false;
    if (ch < 0x20 || ch == 0x7F) return true;
    Insert(std::wstring(1, ch));
    *changed = true;
    return true;
}

void TextField::Draw(ui::Painter& p, ID2D1RenderTarget* rt, IDWriteFactory* dw, const D2D1_RECT_F& r, const std::wstring& placeholder, float unit) {
    const Theme& th = p.theme;
    rect_ = r;
    p.TextField(r, false, focused);
    D2D1_RECT_F in{r.left + ui::Tok::S3, r.top, r.right - std::max(ui::Tok::S3, unit), r.bottom};
    float w = std::max(1.f, in.right - in.left);
    if (text.empty() && !placeholder.empty()) p.Text(placeholder, in, ui::Tok::Body, ui::WithAlpha(th.textDim, focused ? 0.7f : 1.f));
    if (!fmt_) {
        dw->CreateTextFormat(th.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, ui::Tok::Body, L"", &fmt_);
        if (fmt_) { fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); }
    }
    tl_.Reset();
    if (!fmt_) return;
    // One line only: line breaks (font licences, comments) show as spaces, same length so caret positions still match.
    std::wstring shown = text;
    for (wchar_t& c : shown) if (c < L' ') c = L' ';
    dw->CreateTextLayout(shown.c_str(), (UINT32)shown.size(), fmt_.Get(), 100000.f, r.bottom - r.top, &tl_);
    if (!tl_) return;
    DWRITE_TEXT_METRICS m{};
    tl_->GetMetrics(&m);
    float cx = 0, cy = 0;
    DWRITE_HIT_TEST_METRICS hm{};
    tl_->HitTestTextPosition((UINT32)caret, FALSE, &cx, &cy, &hm);
    if (cx - scroll_ > w - 2) scroll_ = cx - w + 2;
    if (cx - scroll_ < 0) scroll_ = cx;
    if (m.widthIncludingTrailingWhitespace - scroll_ < w - 2) scroll_ = std::max(0.f, m.widthIncludingTrailingWhitespace - w + 2);
    float x0 = in.left - scroll_;
    textX_ = x0;
    rt->PushAxisAlignedClip(D2D1_RECT_F{in.left - 1, r.top + 1, in.right + 1, r.bottom - 1}, D2D1_ANTIALIAS_MODE_ALIASED);
    if (focused && HasSel()) {
        size_t a = std::min(anchor, caret), b = std::max(anchor, caret);
        DWRITE_HIT_TEST_METRICS sm[8];
        UINT32 cnt = 0;
        if (SUCCEEDED(tl_->HitTestTextRange((UINT32)a, (UINT32)(b - a), x0, r.top, sm, 8, &cnt)))
            for (UINT32 k = 0; k < cnt; ++k)
                rt->FillRectangle(D2D1_RECT_F{sm[k].left, r.top + 5, sm[k].left + sm[k].width, r.bottom - 5}, p.Brush(ui::WithAlpha(th.accent, 0.4f)));
    }
    rt->DrawTextLayout(D2D1::Point2F(x0, r.top), tl_.Get(), p.Brush(th.text));
    if (focused) {
        float x = std::round(x0 + cx);
        rt->FillRectangle(D2D1_RECT_F{x, r.top + 7, x + 1, r.bottom - 7}, p.Brush(th.text));
    }
    rt->PopAxisAlignedClip();
}

void TextField::MouseAt(D2D1_POINT_2F p, bool down, bool shift) {
    size_t pos = text.size();
    if (tl_) {
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        tl_->HitTestPoint(p.x - textX_, (rect_.bottom - rect_.top) / 2, &trailing, &inside, &m);
        pos = std::min<size_t>(text.size(), m.textPosition + (trailing ? m.length : 0));
    }
    caret = pos;
    if (down && !shift) anchor = pos;
}

// ============================================================================ TextArea: model
enum { kKindOther = 0, kKindType = 1, kKindDelete = 2, kKindBatch = 3 };

void TextArea::SetText(const std::wstring& t) {
    lines_.clear();
    size_t s = 0;
    for (;;) {
        size_t e = t.find(L'\n', s);
        if (e == std::wstring::npos) { lines_.push_back(t.substr(s)); break; }
        lines_.push_back(t.substr(s, e - s));
        s = e + 1;
    }
    caret_ = anchor_ = {};
    scrollY_ = 0; scrollX_ = 0; maxW_ = 0; widest_ = -1;
    hthumb_ = vthumb_ = {};
    revealCaret_ = hbarDrag_ = vbarDrag_ = hbarHot_ = false;
    group_.reset();
    h_.assign(lines_.size(), 0.f);
    dirtyFrom_ = 0;
    cache_.clear();
    fmt_.Reset();
}

std::wstring TextArea::GetText() const {
    size_t n = 0;
    for (auto& l : lines_) n += l.size() + 1;
    std::wstring t;
    t.reserve(n);
    for (size_t i = 0; i < lines_.size(); ++i) { if (i) t += L'\n'; t += lines_[i]; }
    return t;
}

size_t TextArea::CharCount() const {
    size_t n = 0;
    for (auto& l : lines_) n += l.size();
    return n + (lines_.empty() ? 0 : lines_.size() - 1);
}

TPos TextArea::Clamp(TPos p) const {
    p.line = std::clamp(p.line, 0, (int)lines_.size() - 1);
    p.col = std::clamp(p.col, 0, (int)lines_[p.line].size());
    return p;
}

std::wstring TextArea::TextRange(TPos a, TPos b) const {
    if (b < a) std::swap(a, b);
    if (a.line == b.line) return lines_[a.line].substr(a.col, b.col - a.col);
    std::wstring s = lines_[a.line].substr(a.col);
    for (int i = a.line + 1; i < b.line; ++i) { s += L'\n'; s += lines_[i]; }
    s += L'\n';
    s += lines_[b.line].substr(0, b.col);
    return s;
}

TPos TextArea::EndOf(TPos a, const std::wstring& s) const {
    size_t nl = std::count(s.begin(), s.end(), L'\n');
    if (!nl) return {a.line, a.col + (int)s.size()};
    return {a.line + (int)nl, (int)(s.size() - s.find_last_of(L'\n') - 1)};
}

TPos TextArea::RawReplace(TPos a, TPos b, const std::wstring& s, std::wstring* removed) {
    a = Clamp(a); b = Clamp(b);
    if (b < a) std::swap(a, b);
    if (removed) *removed = TextRange(a, b);
    std::wstring head = lines_[a.line].substr(0, a.col), tail = lines_[b.line].substr(b.col);
    std::vector<std::wstring> parts;
    size_t st = 0;
    for (;;) {
        size_t e = s.find(L'\n', st);
        if (e == std::wstring::npos) { parts.push_back(s.substr(st)); break; }
        parts.push_back(s.substr(st, e - st));
        st = e + 1;
    }
    size_t oldCount = lines_.size();
    TPos end{a.line + (int)parts.size() - 1, (int)((parts.size() == 1 ? head.size() : 0) + parts.back().size())};
    editEnd_ = end;
    parts.front() = head + parts.front();
    parts.back() += tail;
    int removeCount = b.line - a.line + 1;
    int common = std::min<int>(removeCount, (int)parts.size());
    for (int k = 0; k < common; ++k) lines_[a.line + k].swap(parts[k]);
    if ((int)parts.size() > removeCount)
        lines_.insert(lines_.begin() + a.line + common, std::make_move_iterator(parts.begin() + common), std::make_move_iterator(parts.end()));
    else if ((int)parts.size() < removeCount)
        lines_.erase(lines_.begin() + a.line + common, lines_.begin() + a.line + removeCount);
    if (lines_.size() != oldCount) {
        // keep known wrapped heights before the edit, forget the rest
        h_.resize(lines_.size());
        std::fill(h_.begin() + a.line, h_.end(), 0.f);
    } else {
        for (int i = a.line; i <= end.line && i < (int)h_.size(); ++i) h_[i] = 0;
    }
    Changed(a.line);
    return end;
}

TPos TextArea::Replace(TPos a, TPos b, const std::wstring& s, int kind, const wchar_t* label) {
    if (applying_ || readOnly) return applying_ ? RawReplace(a, b, s, nullptr) : caret_;
    a = Clamp(a); b = Clamp(b);
    if (b < a) std::swap(a, b);
    TPos caretBefore = caret_, anchorBefore = anchor_;
    std::wstring removed;
    TPos end = RawReplace(a, b, s, &removed);
    double now = NowMs();
    bool merge = group_ && kind != kKindOther && group_->kind == kind &&
                 (kind == kKindBatch || (now - group_->at < 1500 && (kind == kKindDelete || group_->next == a)));
    if (!merge) {
        auto g = std::make_shared<Group>();
        g->kind = kind;
        g->caretBefore = caretBefore;
        g->anchorBefore = anchorBefore;
        group_ = g;
        TextArea* self = this;
        win->PushUndo(label,
            [self, g] {
                self->applying_ = true;
                for (auto it = g->ops.rbegin(); it != g->ops.rend(); ++it) self->RawReplace(it->a, self->EndOf(it->a, it->inserted), it->removed, nullptr);
                self->applying_ = false;
                self->caret_ = g->caretBefore; self->anchor_ = g->anchorBefore;
                self->group_.reset();
                self->EnsureVisible();
                if (self->onChanged) self->onChanged();
            },
            [self, g] {
                self->applying_ = true;
                for (auto& op : g->ops) self->RawReplace(op.a, self->EndOf(op.a, op.removed), op.inserted, nullptr);
                self->applying_ = false;
                self->caret_ = self->anchor_ = g->caretAfter;
                self->group_.reset();
                self->EnsureVisible();
                if (self->onChanged) self->onChanged();
            });
    }
    group_->ops.push_back({a, std::move(removed), s});
    group_->at = now;
    group_->next = end;
    group_->caretAfter = end;
    if (onChanged) onChanged();
    return end;
}

void TextArea::Changed(int fromLine) {
    if (widest_ >= fromLine) { maxW_ = 0; widest_ = -1; }
    cache_.clear();
    dirtyFrom_ = std::min(dirtyFrom_, (size_t)std::max(0, fromLine));
    if (win) win->Invalidate();
}

void TextArea::DeleteSelection(int kind, const wchar_t* label) {
    if (caret_ == anchor_) return;
    TPos a = std::min(caret_, anchor_), b = std::max(caret_, anchor_);
    Replace(a, b, L"", kind, label);
    caret_ = anchor_ = a;
    if (group_) group_->caretAfter = a;
}

void TextArea::InsertText(const std::wstring& s, int kind, const wchar_t* label) {
    if (readOnly) { win->Note(L"This file is open read-only"); return; }
    TPos a = std::min(caret_, anchor_), b = std::max(caret_, anchor_);
    if (a != b) kind = kKindOther;   // replacing a selection is its own step
    TPos end = Replace(a, b, s, kind, label);
    caret_ = anchor_ = end;
    if (group_) group_->caretAfter = end;
    desiredX_ = -1;
    EnsureVisible();
}

TPos TextArea::Left(TPos p, bool word) const {
    if (p.col == 0) return p.line > 0 ? TPos{p.line - 1, (int)lines_[p.line - 1].size()} : p;
    const std::wstring& l = lines_[p.line];
    if (!word) return {p.line, (int)PrevChar(l, p.col)};
    int i = p.col;
    while (i > 0 && iswspace(l[i - 1])) --i;
    if (i > 0 && IsWordChar(l[i - 1])) while (i > 0 && IsWordChar(l[i - 1])) --i;
    else if (i > 0) i = (int)PrevChar(l, i);
    return {p.line, i};
}

TPos TextArea::Right(TPos p, bool word) const {
    const std::wstring& l = lines_[p.line];
    if (p.col >= (int)l.size()) return p.line + 1 < (int)lines_.size() ? TPos{p.line + 1, 0} : p;
    if (!word) return {p.line, (int)NextChar(l, p.col)};
    int i = p.col, n = (int)l.size();
    if (IsWordChar(l[i])) while (i < n && IsWordChar(l[i])) ++i;
    else i = (int)NextChar(l, i);
    while (i < n && iswspace(l[i])) ++i;
    return {p.line, i};
}

void TextArea::SelectAll() {
    anchor_ = {0, 0};
    caret_ = {(int)lines_.size() - 1, (int)lines_.back().size()};
    if (win) win->Invalidate();
}

std::wstring TextArea::Selected() const { return TextRange(anchor_, caret_); }

bool TextArea::Copy() {
    if (caret_ == anchor_) return false;
    if (CopyToClipboard(win->Hwnd(), Selected())) return true;
    win->Note(L"Couldn't copy the selection. Try again.", true);
    return false;
}

void TextArea::ScrollToLine(int line) {
    if (!win || lines_.empty()) return;
    scrollY_ = TopOf(std::clamp(line, 0, int(lines_.size()) - 1));
    win->Invalidate();
}

void TextArea::GoToLine(int line1, int column1) {
    int l = std::clamp(line1, 1, int(lines_.size())) - 1;
    const auto& s = lines_[l];
    int col = std::clamp(column1, 1, int(s.size()) + 1) - 1;
    if (col > 0 && col < int(s.size()) && IS_LOW_SURROGATE(s[col]) && IS_HIGH_SURROGATE(s[col - 1])) --col;
    caret_ = anchor_ = {l, col};
    CloseGroup();
    desiredX_ = -1;
    double top = TopOf(l);
    scrollY_ = std::max(0.0, top - viewH_ / 3);
    EnsureVisible();
    if (onViewChanged) onViewChanged();
}

void TextArea::ReplaceDocument(const std::wstring& text, const wchar_t* label) {
    if (readOnly || lines_.empty()) return;
    CloseGroup();
    Replace({}, {int(lines_.size() - 1), int(lines_.back().size())}, text, kKindOther, label);
    caret_ = anchor_ = {};
    if (group_) group_->caretAfter = caret_;
    CloseGroup();
    EnsureVisible();
}

int TextArea::TrimTrailingWhitespace() {
    if (readOnly) return 0;
    CloseGroup();
    int n = 0;
    for (int i = 0; i < (int)lines_.size(); ++i) {
        const std::wstring& l = lines_[i];
        int e = (int)l.size();
        while (e > 0 && (l[e - 1] == L' ' || l[e - 1] == L'\t')) --e;
        if (e < (int)l.size()) { Replace({i, e}, {i, (int)l.size()}, L"", kKindBatch, L"Trim trailing whitespace"); ++n; }
    }
    CloseGroup();
    caret_ = anchor_ = Clamp(caret_);
    return n;
}

int TextArea::MapLines(const std::function<bool(const std::wstring&, std::wstring&)>& fn, const wchar_t* label) {
    if (readOnly) return 0;
    CloseGroup();
    int n = 0;
    std::wstring out;
    for (int i = 0; i < (int)lines_.size(); ++i) {
        if (!fn(lines_[i], out) || out == lines_[i]) continue;
        Replace({i, 0}, {i, (int)lines_[i].size()}, out, kKindBatch, label);
        ++n;
    }
    CloseGroup();
    caret_ = anchor_ = Clamp(caret_);
    return n;
}

// ============================================================================ TextArea: layout
void TextArea::CreateFormats() {
    const Theme& th = win->GetTheme();
    IDWriteFactory* dw = win->DWrite();
    fmt_.Reset(); gutterFmt_.Reset();
    dw->CreateTextFormat(th.monoFont, nullptr, th.monoWeight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize, L"", &fmt_);
    if (!fmt_) return;
    ComPtr<IDWriteTextLayout> tl;
    dw->CreateTextLayout(L"0000000000", 10, fmt_.Get(), 10000, 1000, &tl);
    DWRITE_TEXT_METRICS m{};
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (tl) { tl->GetMetrics(&m); tl->GetLineMetrics(&lm, 1, &cnt); }
    charW_ = m.widthIncludingTrailingWhitespace > 0 ? m.widthIncludingTrailingWhitespace / 10 : fontSize * 0.6f;
    float natural = lm.height > 0 ? lm.height : fontSize * 1.3f, base = lm.baseline > 0 ? lm.baseline : fontSize;
    lineH_ = std::ceil(natural * 1.15f);
    fmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH_, base + (lineH_ - natural) / 2);
    fmt_->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_EMERGENCY_BREAK : DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_->SetIncrementalTabStop(std::max(1.f, charW_ * tabSize));
    dw->CreateTextFormat(th.monoFont, nullptr, th.monoWeight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize * 0.9f, L"", &gutterFmt_);
    if (gutterFmt_) {
        gutterFmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        gutterFmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        gutterFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    cache_.clear();
    std::fill(h_.begin(), h_.end(), 0.f);
    dirtyFrom_ = 0;
}

void TextArea::SetWrap(bool on) {
    if (wrap == on) return;
    wrap = on;
    scrollX_ = 0;
    desiredX_ = -1;
    revealCaret_ = true; // wait for the new line metrics before scrolling into view
    SettingsChanged();
}

void TextArea::SettingsChanged() {
    maxW_ = 0;
    widest_ = -1;
    hthumb_ = vthumb_ = {};
    hbarHot_ = hbarDrag_ = vbarDrag_ = false;
    fmt_.Reset();
    if (win) win->Invalidate();
    if (onViewChanged) onViewChanged();
}

TextArea::Lay& TextArea::Layout(int line) {
    for (auto& e : cache_) if (e.first == line) return e.second;
    if (cache_.size() > 400) cache_.erase(cache_.begin(), cache_.begin() + 200);
    Lay L;
    const std::wstring& s = lines_[line];
    win->DWrite()->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt_.Get(), wrap ? WrapW() : 1e7f, lineH_, &L.tl);
    if (!L.tl) win->DWrite()->CreateTextLayout(L"", 0, fmt_.Get(), 100, lineH_, &L.tl);
    DWRITE_TEXT_METRICS m{};
    if (L.tl) L.tl->GetMetrics(&m);
    L.h = wrap ? std::max(lineH_, m.height) : lineH_;
    if (!wrap && m.widthIncludingTrailingWhitespace > maxW_) {
        maxW_ = m.widthIncludingTrailingWhitespace;
        widest_ = line;
    }
    if (wrap && line < (int)h_.size() && h_[line] != L.h) {
        h_[line] = L.h;
        dirtyFrom_ = std::min(dirtyFrom_, (size_t)line);
    }
    cache_.push_back({line, std::move(L)});
    return cache_.back().second;
}

float TextArea::LineH(int line) {
    if (!wrap) return lineH_;
    if (line < (int)h_.size() && h_[line] > 0) return h_[line];
    float perRow = std::max(1.f, std::floor(WrapW() / std::max(1.f, charW_)));
    return lineH_ * std::max(1.f, std::ceil(lines_[line].size() / perRow));
}

void TextArea::Prefix() {
    if (!wrap) return;
    size_t n = lines_.size();
    if (h_.size() != n) { h_.resize(n, 0.f); dirtyFrom_ = 0; }
    if (tops_.size() != n + 1) { tops_.resize(n + 1); dirtyFrom_ = 0; }
    if (dirtyFrom_ > n) return;
    tops_[0] = 0;
    for (size_t i = std::max<size_t>(dirtyFrom_, 0); i < n; ++i) tops_[i + 1] = tops_[i] + LineH((int)i);
    dirtyFrom_ = SIZE_MAX;
}

int TextArea::LineAtY(double y) {
    int n = (int)lines_.size();
    if (!wrap) return std::clamp(int(y / lineH_), 0, n - 1);
    Prefix();
    auto it = std::upper_bound(tops_.begin(), tops_.end(), y);
    return std::clamp(int(it - tops_.begin()) - 1, 0, n - 1);
}

float TextArea::CaretX(TPos p) {
    Lay& L = Layout(p.line);
    if (!L.tl) return 0;
    float x, y;
    DWRITE_HIT_TEST_METRICS hm{};
    L.tl->HitTestTextPosition((UINT32)p.col, FALSE, &x, &y, &hm);
    return x;
}

TPos TextArea::HitTest(D2D1_POINT_2F pt) {
    double y = std::clamp<double>(pt.y + scrollY_, 0, std::max(0.0, (wrap ? DocH() : lines_.size() * (double)lineH_) - 1));
    int line = LineAtY(y);
    double top = wrap ? TopOf(line) : line * (double)lineH_;
    Lay& L = Layout(line);
    if (!L.tl) return {line, 0};
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    L.tl->HitTestPoint(pt.x - (TextLeft() - scrollX_), float(y - top), &trailing, &inside, &m);
    return Clamp({line, (int)(m.textPosition + (trailing ? m.length : 0))});
}

void TextArea::EnsureVisible() {
    if (!fmt_ || !win) { if (win) win->Invalidate(); return; }
    double top = wrap ? TopOf(caret_.line) : caret_.line * (double)lineH_;
    // caret row inside a wrapped line
    Lay& L = Layout(caret_.line);
    if (!L.tl) { win->Invalidate(); return; }
    float cx, cy;
    DWRITE_HIT_TEST_METRICS hm{};
    L.tl->HitTestTextPosition((UINT32)caret_.col, FALSE, &cx, &cy, &hm);
    double y0 = top + hm.top, y1 = y0 + lineH_;
    float barH = barMode_ ? (barRect_.bottom + 4) : 0.f;
    if (y0 < scrollY_ + barH) scrollY_ = std::max(0.0, y0 - barH);
    if (y1 > scrollY_ + PageHeight()) scrollY_ = y1 - PageHeight();
    if (!wrap) {
        float avail = viewW_ - TextLeft() - 16;
        if (cx - scrollX_ < 0) scrollX_ = std::max(0.f, cx - 40);
        else if (cx - scrollX_ > avail) scrollX_ = cx - avail + 40;
    } else scrollX_ = 0;
    win->Invalidate();
    if (onViewChanged) onViewChanged();
}

void TextArea::Resize(D2D1_SIZE_F size) {
    bool w = std::fabs(size.width - viewW_) > 0.5f;
    viewW_ = size.width;
    viewH_ = size.height;
    if (w && wrap) { cache_.clear(); std::fill(h_.begin(), h_.end(), 0.f); dirtyFrom_ = 0; }
}

// ============================================================================ TextArea: rendering
void TextArea::Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    const Theme& th = win->GetTheme();
    if (std::fabs(rc.right - viewW_) > 0.5f || std::fabs(rc.bottom - viewH_) > 0.5f) Resize({rc.right, rc.bottom});
    if (!fmt_) CreateFormats();
    if (!fmt_) return;
    {
        ComPtr<ID2D1SolidColorBrush> bg;
        dc->CreateSolidColorBrush(th.bg, &bg);
        if (bg) dc->FillRectangle(rc, bg.Get());   // text page background (the canvas default is a neutral grey)
    }
    if (!brushes_) {
        dc->CreateSolidColorBrush(th.text, &brush_[0]);                                        // text
        dc->CreateSolidColorBrush(ui::WithAlpha(th.accent, th.dark ? 0.35f : 0.28f), &brush_[1]);   // selection
        dc->CreateSolidColorBrush(ui::WithAlpha(th.textDim, 0.8f), &brush_[2]);                // gutter text
        dc->CreateSolidColorBrush(th.findHit, &brush_[3]);   // find hits
        dc->CreateSolidColorBrush(th.rowAlt, &brush_[4]);  // current line / gutter
        dc->CreateSolidColorBrush(th.border, &brush_[5]);
        brushes_ = true;
    }
    int digits = 1;
    for (size_t v = lines_.size(); v >= 10; v /= 10) ++digits;
    float gw = lineNumbers ? std::ceil(std::max(digits, 3) * charW_ * 0.9f + 22.f) : 4.f;
    if (gw != gutterW_) { gutterW_ = gw; if (wrap) { cache_.clear(); std::fill(h_.begin(), h_.end(), 0.f); dirtyFrom_ = 0; } }
    if (revealCaret_) { revealCaret_ = false; EnsureVisible(); }
    double docH = wrap ? DocH() : lines_.size() * (double)lineH_;
    scrollY_ = std::clamp(scrollY_, 0.0, std::max(0.0, docH - PageHeight() + lineH_ * 2));
    if (!wrap && maxW_ == 0 && scrollX_ > 0) Layout(LineAtY(scrollY_));
    scrollX_ = std::clamp(scrollX_, 0.f, MaxX());
    int first = LineAtY(scrollY_);
    firstVisible = afterVisible = first;
    double y = (wrap ? TopOf(first) : first * (double)lineH_) - scrollY_;
    TPos sa = std::min(caret_, anchor_), sb = std::max(caret_, anchor_);
    bool hasSel = sa != sb;
    std::wstring q = (barMode_ == 1 || barMode_ == 2) ? findF_.text : L"";
    std::wstring fq = q;
    if (!matchCase_) for (auto& c : fq) c = Fold(c);
    struct Row { int i; float y; };
    std::vector<Row> rows;
    dc->PushAxisAlignedClip(D2D1::RectF(gutterW_, 0, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
    for (int i = first; i < (int)lines_.size() && y < viewH_; ++i) {
        Lay& L = Layout(i);
        afterVisible = i + 1;
        if (!L.tl) { y += L.h; continue; }
        if (decorateLine && !L.styled) L.styled = decorateLine(i, L.tl.Get(), dc);
        float ly = (float)y, x = TextLeft() - scrollX_;
        rows.push_back({i, ly});
        if (i == caret_.line && !hasSel) dc->FillRectangle(D2D1::RectF(gutterW_, ly, viewW_, ly + L.h), brush_[4].Get());
        auto fillRange = [&](UINT32 a, UINT32 n, ID2D1Brush* br) {
            // A single selection can span thousands of visual rows in minified data.
            // Limit hit-test storage to the visible rows, including the two clipped edges.
            if (wrap && L.h > viewH_ + lineH_ * 2 && n > 256) {
                auto rowAt = [&](float y, UINT32 fallback) {
                    DWRITE_HIT_TEST_METRICS hit{};
                    BOOL trailing{}, inside{};
                    if (y <= 0 || y >= L.h || FAILED(L.tl->HitTestPoint(0, y, &trailing, &inside, &hit)))
                        return fallback;
                    return hit.textPosition;
                };
                const auto stop = std::min(a + n, rowAt(viewH_ + lineH_ * 2 - ly, a + n));
                a = std::max(a, rowAt(-ly - lineH_, a));
                if (a >= stop) return;
                n = stop - a;
            }
            DWRITE_HIT_TEST_METRICS localHits[16];
            auto* hm = localHits;
            UINT32 cnt = 0;
            std::vector<DWRITE_HIT_TEST_METRICS> extra;
            if (FAILED(L.tl->HitTestTextRange(a, n, x, ly, hm, 16, &cnt))) {
                if (cnt <= 16 || cnt > 65536) return;
                extra.resize(cnt);
                hm = extra.data();
                if (FAILED(L.tl->HitTestTextRange(a, n, x, ly, hm, UINT32(extra.size()), &cnt))) return;
            }
            for (UINT32 k = 0; k < cnt; ++k)
                dc->FillRectangle(D2D1::RectF(hm[k].left, hm[k].top, hm[k].left + std::max(hm[k].width, 3.f), hm[k].top + hm[k].height), br);
        };
        if (!fq.empty()) {
            const std::wstring& l = lines_[i];
            for (size_t k = 0; k + fq.size() <= l.size(); ++k)
                if (MatchAt(l, k)) { fillRange((UINT32)k, (UINT32)fq.size(), brush_[3].Get()); k += fq.size() - 1; }
        }
        if (hasSel && i >= sa.line && i <= sb.line) {
            int c0 = i == sa.line ? sa.col : 0, c1 = i == sb.line ? sb.col : (int)lines_[i].size();
            if (c1 > c0) fillRange(c0, c1 - c0, brush_[1].Get());
            if (i < sb.line) {   // the line break
                float ex, ey;
                DWRITE_HIT_TEST_METRICS hm{};
                L.tl->HitTestTextPosition((UINT32)lines_[i].size(), FALSE, &ex, &ey, &hm);
                dc->FillRectangle(D2D1::RectF(x + ex, ly + ey, x + ex + 6, ly + ey + hm.height), brush_[1].Get());
            }
        }
        dc->DrawTextLayout(D2D1::Point2F(x, ly), L.tl.Get(), brush_[0].Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
        if (i == caret_.line && barFocus_ == 0 && !readOnly) {
            float cx, cy;
            DWRITE_HIT_TEST_METRICS hm{};
            L.tl->HitTestTextPosition((UINT32)caret_.col, FALSE, &cx, &cy, &hm);
            float px = std::round(x + cx);
            dc->FillRectangle(D2D1::RectF(px, ly + cy + 1, px + 1.5f, ly + cy + hm.height - 1), brush_[0].Get());
        }
        y += L.h;
    }
    dc->PopAxisAlignedClip();
    // gutter
    if (lineNumbers) {
        dc->FillRectangle(D2D1::RectF(0, 0, gutterW_, viewH_), brush_[4].Get());
        wchar_t num[16];
        for (auto& r : rows) {
            int n = swprintf_s(num, L"%d", r.i + 1);
            brush_[2]->SetColor(r.i == caret_.line ? th.text : ui::WithAlpha(th.textDim, 0.8f));
            dc->DrawText(num, n, gutterFmt_.Get(), D2D1::RectF(0, r.y + (lineH_ - fontSize * 1.15f) / 2 + 1, gutterW_ - 10, r.y + lineH_), brush_[2].Get());
        }
    }
    // Use measured lines only. Scanning an entire file for its longest line would block typing.
    hthumb_ = {};
    const float page = PageHeight(), track = viewW_ - 14 - TextLeft();
    if (MaxX() > 0 && track > 28 && viewH_ > 12) {
        const float len = std::max(28.f, track * WrapW() / (WrapW() + MaxX()));
        const float x = TextLeft() + (track - len) * (scrollX_ / MaxX());
        hthumb_ = D2D1::RectF(x, page, x + len, viewH_);
        brush_[2]->SetColor(th.bg);
        dc->FillRectangle(D2D1::RectF(gutterW_, page, viewW_, viewH_), brush_[2].Get());
        ui::DrawScrollThumb(dc, brush_[2].Get(), th, hthumb_, hbarHot_ || hbarDrag_, true);
    }
    vthumb_ = {};
    if (wrap) docH = DocH();
    if (docH > page + 1 && page > 36) {
        float len = std::clamp(float(page * page / docH), 28.f, page - 8.f);
        float ty = 4 + float(scrollY_ / std::max(1.0, docH - page + lineH_ * 2)) * (page - 8 - len);
        vthumb_ = D2D1::RectF(viewW_ - 9, ty, viewW_ - 3, ty + len);
        ui::DrawScrollThumb(dc, brush_[2].Get(), th, D2D1::RectF(viewW_ - 12, ty, viewW_, ty + len), barHot_ || vbarDrag_);
    }
    if (barMode_) {
        ui::Painter p(dc, th, win->DWrite());
        BarRender(p, dc);
    }
}

// ============================================================================ TextArea: input
bool TextArea::Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    if (!fmt_) return false;
    if (!hbarDrag_ && !vbarDrag_ && barMode_ && (ui::InRect(barRect_, pt) || (msg != WM_MOUSEWHEEL && barFocus_ && msg != WM_LBUTTONDOWN && (wp & MK_LBUTTON)))) {
        if (BarMouse(msg, pt, wp)) return true;
    }
    switch (msg) {
    case WM_MOUSEWHEEL: {
        float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
        UINT keys = GET_KEYSTATE_WPARAM(wp);
        if (keys & MK_CONTROL) { fontSize = std::clamp(fontSize + (d > 0 ? 1.f : -1.f), 7.f, 48.f); SettingsChanged(); return true; }
        if ((keys & MK_SHIFT) && !wrap) scrollX_ = std::clamp(scrollX_ - d * charW_ * 8, 0.f, MaxX());
        else scrollY_ = std::max(0.0, scrollY_ - d * lineH_ * 3);
        win->Invalidate();
        return true;
    }
    case WM_LBUTTONDOWN: {
        if (InHBar(pt)) {
            if (pt.x >= hthumb_.left && pt.x <= hthumb_.right) {
                hbarDrag_ = true;
                hbarGrab_ = pt.x - hthumb_.left;
            } else scrollX_ = std::clamp(scrollX_ + (pt.x < hthumb_.left ? -1 : 1) * WrapW() * .9f, 0.f, MaxX());
            win->Invalidate();
            return true;
        }
        barFocus_ = 0;
        findF_.focused = replF_.focused = false;
        if (vthumb_.right > 0 && pt.x >= viewW_ - 14) {
            if (pt.y >= vthumb_.top && pt.y <= vthumb_.bottom) { vbarDrag_ = true; vbarGrab_ = pt.y - vthumb_.top; }
            else scrollY_ += (pt.y < vthumb_.top ? -1 : 1) * (viewH_ - lineH_ * 2);
            win->Invalidate();
            return true;
        }
        double now = NowMs();
        TPos p = HitTest(pt);
        if (clicks_ == 2 && now - lastClickT_ < 500) {   // third click: the whole line
            clicks_ = 3;
            anchor_ = {p.line, 0};
            caret_ = p.line + 1 < (int)lines_.size() ? TPos{p.line + 1, 0} : TPos{p.line, (int)lines_[p.line].size()};
        } else {
            clicks_ = 1;
            caret_ = p;
            if (!(wp & MK_SHIFT)) anchor_ = p;
            selecting_ = true;
        }
        lastClickT_ = now;
        desiredX_ = -1;
        CloseGroup();
        win->Invalidate();
        if (onViewChanged) onViewChanged();
        return true;
    }
    case WM_LBUTTONDBLCLK: {
        if (InHBar(pt)) return true;
        TPos p = HitTest(pt);
        const std::wstring& l = lines_[p.line];
        int a = p.col, b = p.col;
        if (a < (int)l.size() && IsWordChar(l[a])) { while (a > 0 && IsWordChar(l[a - 1])) --a; while (b < (int)l.size() && IsWordChar(l[b])) ++b; }
        else if (a > 0 && IsWordChar(l[a - 1])) { while (a > 0 && IsWordChar(l[a - 1])) --a; }
        else if (b < (int)l.size()) ++b;
        anchor_ = {p.line, a};
        caret_ = {p.line, b};
        clicks_ = 2;
        lastClickT_ = NowMs();
        win->Invalidate();
        return true;
    }
    case WM_MOUSEMOVE:
        if (bool hot = vthumb_.right > 0 && pt.x >= viewW_ - 14 && pt.x < viewW_; hot != barHot_) { barHot_ = hot; win->Invalidate(); }
        if (hbarHot_ != InHBar(pt)) { hbarHot_ = InHBar(pt); win->Invalidate(); }
        if (!(wp & MK_LBUTTON)) hbarDrag_ = vbarDrag_ = false;
        if (hbarDrag_) {
            const float travel = viewW_ - 14 - TextLeft() - (hthumb_.right - hthumb_.left);
            if (travel > 0) scrollX_ = std::clamp((pt.x - TextLeft() - hbarGrab_) / travel, 0.f, 1.f) * MaxX();
            win->Invalidate();
            return true;
        }
        if (vbarDrag_) {
            double docH = wrap ? DocH() : lines_.size() * (double)lineH_;
            float len = vthumb_.bottom - vthumb_.top, track = PageHeight() - 8 - len;
            if (track > 0) scrollY_ = std::clamp((pt.y - vbarGrab_ - 4) / track, 0.f, 1.f) * std::max(1.0, docH - PageHeight() + lineH_ * 2);
            win->Invalidate();
            return true;
        }
        if (selecting_ && (wp & MK_LBUTTON)) {
            if (pt.y < 0) scrollY_ = std::max(0.0, scrollY_ + pt.y * 0.5);
            if (pt.y > viewH_) scrollY_ += (pt.y - viewH_) * 0.5;
            caret_ = HitTest(pt);
            win->Invalidate();
            if (onViewChanged) onViewChanged();
            return true;
        }
        return false;
    case WM_LBUTTONUP:
        if (hbarDrag_ || vbarDrag_) win->Invalidate();
        selecting_ = hbarDrag_ = vbarDrag_ = false;
        return true;
    case WM_RBUTTONUP: {
        if (InHBar(pt) || (barMode_ && ui::InRect(barRect_, pt)) || (vthumb_.right > 0 && pt.x >= viewW_ - 14)) return true;
        barFocus_ = 0;
        findF_.focused = replF_.focused = false;
        const TPos p = HitTest(pt), a = std::min(anchor_, caret_), b = std::max(anchor_, caret_);
        if (a == b || p < a || b < p) {   // beside the selection: the cursor goes there first
            caret_ = anchor_ = p;
            desiredX_ = -1;
            CloseGroup();
            if (onViewChanged) onViewChanged();
        }
        win->Invalidate();
        if (const UINT vk = EditMenu(win->Hwnd(), anchor_ != caret_, !readOnly)) Key(vk, true, false);
        return true;
    }
    }
    return false;
}

HCURSOR TextArea::Cursor(D2D1_POINT_2F pt) {
    if (barMode_ && ui::InRect(barRect_, pt)) return findF_.Hit(pt) || replF_.Hit(pt) ? LoadCursor(nullptr, IDC_IBEAM) : nullptr;
    if (InHBar(pt) || hbarDrag_ || pt.x >= viewW_ - 14 || pt.x < gutterW_) return nullptr;
    return LoadCursor(nullptr, IDC_IBEAM);
}

bool TextArea::Key(UINT vk, bool ctrl, bool shift) {
    if (barMode_ && BarKey(vk, ctrl, shift)) return true;
    if (vk == VK_ESCAPE && barMode_) { CloseBar(); return true; }
    if (keys::Is(L"doc.find", vk, ctrl, shift)) { OpenBar(1); return true; }
    if (ctrl && vk == 'H') { OpenBar(readOnly ? 1 : 2); return true; }
    if (ctrl && vk == 'G') { OpenBar(3); return true; }
    if (keys::Is(L"doc.find_next", vk, ctrl, shift)) { if (!findF_.text.empty()) FindNext(1); else OpenBar(1); return true; }
    if (keys::Is(L"doc.find_prev", vk, ctrl, shift)) { if (!findF_.text.empty()) FindNext(-1); else OpenBar(1); return true; }
    if (ctrl && (keys::Is(L"zoom_in", vk, ctrl, shift) || keys::Is(L"zoom_out", vk, ctrl, shift) || keys::Is(L"zoom_fit", vk, ctrl, shift))) {
        fontSize = keys::Is(L"zoom_fit", vk, ctrl, shift) ? 13.f : std::clamp(fontSize + (keys::Is(L"zoom_in", vk, ctrl, shift) ? 1.f : -1.f), 7.f, 48.f);
        SettingsChanged();
        return true;
    }
    auto move = [&](TPos p, bool keepX = false) {
        caret_ = Clamp(p);
        if (!shift) anchor_ = caret_;
        if (!keepX) desiredX_ = -1;
        CloseGroup();
        EnsureVisible();
        return true;
    };
    auto vertical = [&](double dy) {
        Lay& L = Layout(caret_.line);
        if (!L.tl) return false;
        float cx, cy;
        DWRITE_HIT_TEST_METRICS hm{};
        L.tl->HitTestTextPosition((UINT32)caret_.col, FALSE, &cx, &cy, &hm);
        if (desiredX_ < 0) desiredX_ = cx;
        double top = wrap ? TopOf(caret_.line) : caret_.line * (double)lineH_;
        double y = top + cy + lineH_ / 2 + dy;
        double docH = wrap ? DocH() : lines_.size() * (double)lineH_;
        if (y < 0) return move({0, 0}, true);
        if (y >= docH) return move({(int)lines_.size() - 1, (int)lines_.back().size()}, true);
        TPos p = HitTest(D2D1::Point2F(desiredX_ + TextLeft() - scrollX_, float(y - scrollY_)));
        return move(p, true);
    };
    TPos sa = std::min(caret_, anchor_), sb = std::max(caret_, anchor_);
    switch (vk) {
    case VK_LEFT: if (!shift && sa != sb) return move(sa); return move(Left(caret_, ctrl));
    case VK_RIGHT: if (!shift && sa != sb) return move(sb); return move(Right(caret_, ctrl));
    case VK_UP: if (ctrl) { scrollY_ = std::max(0.0, scrollY_ - lineH_); win->Invalidate(); return true; } return vertical(-lineH_);
    case VK_DOWN: if (ctrl) { scrollY_ += lineH_; win->Invalidate(); return true; } return vertical(lineH_);
    case VK_PRIOR: scrollY_ = std::max(0.0, scrollY_ - (viewH_ - lineH_)); return vertical(-(viewH_ - lineH_));
    case VK_NEXT: scrollY_ += viewH_ - lineH_; return vertical(viewH_ - lineH_);
    case VK_HOME: {
        if (ctrl) return move({0, 0});
        const std::wstring& l = lines_[caret_.line];
        int ind = 0;
        while (ind < (int)l.size() && (l[ind] == L' ' || l[ind] == L'\t')) ++ind;
        return move({caret_.line, caret_.col == ind ? 0 : ind});   // smart home
    }
    case VK_END: return move(ctrl ? TPos{(int)lines_.size() - 1, (int)lines_.back().size()} : TPos{caret_.line, (int)lines_[caret_.line].size()});
    case VK_BACK:
        if (readOnly) return true;
        if (sa == sb) { anchor_ = Left(caret_, ctrl); if (anchor_ == caret_) return true; }
        DeleteSelection(kKindDelete, L"Delete");
        EnsureVisible();
        return true;
    case VK_DELETE:
        if (readOnly) return true;
        if (shift && sa != sb) {
            if (Copy()) { DeleteSelection(kKindOther, L"Cut"); EnsureVisible(); }
            return true;
        }
        if (sa == sb) { anchor_ = Right(caret_, ctrl); if (anchor_ == caret_) return true; }
        DeleteSelection(kKindDelete, L"Delete");
        EnsureVisible();
        return true;
    case VK_RETURN: {
        if (ctrl || readOnly) return readOnly;
        // auto-indent: keep the current line's leading whitespace
        const std::wstring& l = lines_[caret_.line];
        int ind = 0, lim = std::min(sa.line == caret_.line ? sa.col : (int)l.size(), (int)l.size());
        while (ind < lim && (l[ind] == L' ' || l[ind] == L'\t')) ++ind;
        InsertText(L"\n" + l.substr(0, ind), kKindOther, L"New line");
        return true;
    }
    case VK_TAB: {
        if (ctrl) return false;
        if (readOnly) return true;
        if (sa.line != sb.line || shift) {
            // indent / unindent the selected lines (one undo step)
            int last = sb.line - (sb.col == 0 && sb.line > sa.line ? 1 : 0);
            CloseGroup();
            for (int li = sa.line; li <= last; ++li) {
                const std::wstring& l = lines_[li];
                if (!shift) Replace({li, 0}, {li, 0}, insertSpaces ? std::wstring(tabSize, L' ') : L"\t", kKindBatch, L"Indent");
                else {
                    int n = 0;
                    if (!l.empty() && l[0] == L'\t') n = 1;
                    else while (n < tabSize && n < (int)l.size() && l[n] == L' ') ++n;
                    if (n) Replace({li, 0}, {li, n}, L"", kKindBatch, L"Unindent");
                }
            }
            CloseGroup();
            anchor_ = {sa.line, 0};
            caret_ = Clamp({last, (int)lines_[last].size()});
            EnsureVisible();
            return true;
        }
        if (insertSpaces) InsertText(std::wstring(tabSize - sa.col % std::max(1, tabSize), L' '), kKindType, L"Typing");
        else InsertText(L"\t", kKindType, L"Typing");
        return true;
    }
    case VK_INSERT:
        if (ctrl) { Copy(); return true; }

        if (shift && !readOnly) { InsertText(ClipboardText(win->Hwnd()), kKindOther, L"Paste"); return true; }
        return false;
    }
    if (ctrl && !shift) {
        switch (vk) {
        case 'A': SelectAll(); return true;
        case 'C': Copy(); return true;
        case 'X': if (!readOnly && sa != sb && Copy()) { DeleteSelection(kKindOther, L"Cut"); EnsureVisible(); } return true;
        case 'V': if (!readOnly) { std::wstring t = ClipboardText(win->Hwnd()); if (!t.empty()) InsertText(t, kKindOther, L"Paste"); } return true;
        }
    }
    return false;
}

bool TextArea::Char(wchar_t ch) {
    if (barMode_ && barFocus_) {
        if (ch == L'\r' || ch == L'\t') return true;
        TextField& f = barFocus_ == 2 ? replF_ : findF_;
        bool changed = false;
        f.Char(ch, &changed);
        if (changed && barFocus_ == 1) BarChanged();
        win->Invalidate();
        return true;
    }
    if (readOnly) { win->Note(L"This file is open read-only"); return true; }
    if (ch == L'\r' || ch == L'\t') return true;   // Enter / Tab are handled as keys (Key)
    if (ch < 0x20) return false;
    InsertText(std::wstring(1, ch), kKindType, L"Typing");
    return true;
}

// ============================================================================ TextArea: find / replace / go to
void TextArea::SetFind(const std::wstring& q, const std::wstring& repl, bool mc, bool ww) {
    findF_.Set(q);
    replF_.Set(repl);
    matchCase_ = mc;
    wholeWord_ = ww;
    if (!barMode_) barMode_ = 2;
    BarChanged();
}

bool TextArea::MatchAt(const std::wstring& line, size_t i) const {
    const std::wstring& q = findF_.text;
    size_t m = q.size();
    if (!m || i + m > line.size()) return false;
    for (size_t k = 0; k < m; ++k) {
        wchar_t a = line[i + k], b = q[k];
        if (matchCase_ ? a != b : Fold(a) != Fold(b)) return false;
    }
    if (wholeWord_) {
        if (i > 0 && IsWordChar(line[i - 1]) && IsWordChar(q.front())) return false;
        if (i + m < line.size() && IsWordChar(line[i + m]) && IsWordChar(q.back())) return false;
    }
    return true;
}

bool TextArea::FindFrom(TPos from, int dir, TPos* a, TPos* b, bool wrapAround) {
    const std::wstring& q = findF_.text;
    if (q.empty()) return false;
    int n = (int)lines_.size(), m = (int)q.size();
    for (int step = 0; step <= n; ++step) {
        int li = ((from.line + (dir > 0 ? step : -step)) % n + n) % n;
        if (!wrapAround && ((dir > 0 && from.line + step >= n) || (dir < 0 && from.line - step < 0))) return false;
        const std::wstring& l = lines_[li];
        if (dir > 0) {
            int start = step == 0 ? from.col : 0;
            for (int i = start; i + m <= (int)l.size(); ++i)
                if (MatchAt(l, i)) { *a = {li, i}; *b = {li, i + m}; return true; }
        } else {
            int start = step == 0 ? from.col - m : (int)l.size() - m;
            for (int i = start; i >= 0; --i)
                if (MatchAt(l, i)) { *a = {li, i}; *b = {li, i + m}; return true; }
        }
    }
    // the part of the first line before / after `from` (wrapped around)
    return false;
}

int TextArea::CountMatches(int* currentIndex) {
    if (currentIndex) *currentIndex = -1;
    if (findF_.text.empty()) return 0;
    if (CharCount() > (8u << 20)) return -1;
    int count = 0;
    TPos sa = std::min(caret_, anchor_);
    size_t m = findF_.text.size();
    for (int li = 0; li < (int)lines_.size(); ++li) {
        const std::wstring& l = lines_[li];
        for (size_t i = 0; i + m <= l.size(); ++i)
            if (MatchAt(l, i)) {
                if (currentIndex && sa == TPos{li, (int)i} && caret_ != anchor_) *currentIndex = count;
                ++count;
                i += m - 1;
            }
    }
    return count;
}

bool TextArea::FindNext(int dir, bool wrapAround) {
    TPos from = dir > 0 ? std::max(caret_, anchor_) : std::min(caret_, anchor_);
    TPos a, b;
    if (!FindFrom(from, dir, &a, &b, wrapAround)) {
        win->NoteInfo(findF_.text.empty() ? L"" : L"“" + findF_.text + L"” not found");
        BarChanged();
        return false;
    }
    anchor_ = a;
    caret_ = b;
    CloseGroup();
    EnsureVisible();
    int cur = -1, n = CountMatches(&cur);
    countText_ = n < 0 ? L"" : n == 0 ? L"No results" : Format(L"%d of %d", cur + 1, n);
    win->Invalidate();
    return true;
}

void TextArea::ReviewReplaceAll() {
    if (readOnly) return;
    if (onReview) { onReview(findF_.text, replF_.text, matchCase_, wholeWord_); return; }
    int count = CountMatches(nullptr);
    if (!count) return;
    std::wstring scope = count < 0 ? L"all matches" : Format(L"%d matches", count);
    if (win->Ask(L"Replace " + scope + L"?", L"Find: " + findF_.text + L"\nReplace with: " + replF_.text +
                 L"\nUndo restores the entire replacement.", {L"Replace all"}, L"", nullptr, -1) == 0) ReplaceAll();
}

int TextArea::ReplaceAll() {
    if (readOnly || findF_.text.empty()) return 0;
    CloseGroup();
    int count = 0;
    size_t m = findF_.text.size();
    std::wstring with = replF_.text;
    for (int li = (int)lines_.size() - 1; li >= 0; --li) {
        // collect matches of the line first, then replace right to left (columns stay valid)
        std::vector<int> hits;
        const std::wstring& l = lines_[li];
        for (size_t i = 0; i + m <= l.size(); ++i) if (MatchAt(l, i)) { hits.push_back((int)i); i += m - 1; }
        for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
            Replace({li, *it}, {li, *it + (int)m}, with, kKindBatch, L"Replace all");
            ++count;
        }
    }
    CloseGroup();
    caret_ = anchor_ = Clamp(caret_);
    BarChanged();
    win->Note(count ? Format(L"Replaced %d occurrence%s", count, count == 1 ? L"" : L"s") : L"Nothing to replace");
    return count;
}

void TextArea::OpenBar(int mode) {
    barMode_ = mode;
    barFocus_ = 1;
    findF_.focused = true;
    replF_.focused = false;
    findF_.digitsOnly = mode == 3;
    if (mode == 3) findF_.Set(std::to_wstring(caret_.line + 1));
    else {
        std::wstring sel = caret_.line == anchor_.line ? Selected() : L"";
        if (!sel.empty() && sel.size() < 200) findF_.Set(sel);
    }
    findF_.SelectAll();
    BarChanged();
    win->Invalidate();
}

void TextArea::CloseBar() {
    barMode_ = 0;
    barFocus_ = 0;
    findF_.focused = replF_.focused = false;
    if (findF_.digitsOnly) { findF_.text.clear(); findF_.digitsOnly = false; }
    win->Invalidate();
}

void TextArea::BarChanged() {
    if (barMode_ == 1 || barMode_ == 2) {
        int cur = -1, n = CountMatches(&cur);
        countText_ = findF_.text.empty() || n < 0 ? L"" : n == 0 ? L"No results" : cur >= 0 ? Format(L"%d of %d", cur + 1, n) : Format(L"%d found", n);
    }
    win->Invalidate();
}

void TextArea::BarRender(ui::Painter& p, ID2D1DeviceContext* dc) {
    const Theme& th = win->GetTheme();
    bool repl = barMode_ == 2, go = barMode_ == 3;
    float w = std::min(470.f, viewW_ - gutterW_ - 24), rowH = 36;
    float h = 8 + rowH + (repl ? rowH : 0) + 6;
    barRect_ = D2D1::RectF(viewW_ - 16 - w, 8, viewW_ - 16, 8 + h);
    p.Panel(barRect_, 8.f);
    float cy = barRect_.top + 4 + rowH / 2, bx = barRect_.right - 6;
    auto place = [&](ui::Button& b, float bw = 30) { b.rect = D2D1::RectF(bx - bw, cy - 15, bx, cy + 15); bx -= bw + 2; };
    place(bClose_);
    if (!go) {
        bx -= 4;
        place(bNext_); place(bPrev_); place(bWord_); place(bCase_);
        bCase_.toggled = matchCase_;
        bWord_.toggled = wholeWord_;
        D2D1_RECT_F cr = D2D1::RectF(bx - 74, cy - 15, bx - 2, cy + 15);
        p.Text(countText_, cr, 12.f, countText_ == L"No results" ? th.critical : th.textDim, 1);
        bx -= 76;
    } else {
        place(bNext_, 52);
    }
    D2D1_RECT_F fr = D2D1::RectF(barRect_.left + 8, cy - 14, bx - 2, cy + 14);
    findF_.Draw(p, dc, win->DWrite(), fr, go ? Format(L"Line number (1–%zu)", lines_.size()) : L"Find");
    p.IconButton(bClose_, ui::Icon::Close, 11.f);
    if (go) {
        p.TextButton(bNext_, L"Go", true);
    } else {
        p.IconButton(bCase_, ui::Icon::CaseSensitive, 14.f);
        p.IconButton(bWord_, 0xE8E9, 14.f);   // "whole word" (Segoe: Bold-ish "ab" glyph substitute)
        p.IconButton(bPrev_, ui::Icon::Up, 12.f);
        p.IconButton(bNext_, ui::Icon::Down, 12.f);
    }
    if (repl) {
        float cy2 = cy + rowH;
        float rbx = barRect_.right - 6;
        bAll_.rect = D2D1::RectF(rbx - 92, cy2 - 15, rbx, cy2 + 15);
        rbx -= 96;
        bRepl_.rect = D2D1::RectF(rbx - 76, cy2 - 15, rbx, cy2 + 15);
        rbx -= 80;
        replF_.Draw(p, dc, win->DWrite(), D2D1::RectF(barRect_.left + 8, cy2 - 14, rbx, cy2 + 14), L"Replace with");
        bRepl_.enabled = bAll_.enabled = !readOnly;
        p.TextButton(bRepl_, L"Replace");
        p.TextButton(bAll_, onReview ? L"Review all" : L"Replace all");
    }
}

bool TextArea::BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    bool go = barMode_ == 3;
    if (bClose_.Track(msg, pt)) { CloseBar(); return true; }
    if (go) {
        if (bNext_.Track(msg, pt)) { GoToLine(_wtoi(findF_.text.c_str())); CloseBar(); return true; }
    } else {
        if (bCase_.Track(msg, pt)) { matchCase_ = !matchCase_; BarChanged(); return true; }
        if (bWord_.Track(msg, pt)) { wholeWord_ = !wholeWord_; BarChanged(); return true; }
        if (bPrev_.Track(msg, pt)) { FindNext(-1); return true; }
        if (bNext_.Track(msg, pt)) { FindNext(1); return true; }
        if (barMode_ == 2) {
            if (bRepl_.Track(msg, pt)) { BarKey(VK_RETURN, false, false); return true; }
            if (bAll_.Track(msg, pt)) {
                ReviewReplaceAll();
                return true;
            }
        }
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
        TextField* f = findF_.Hit(pt) ? &findF_ : (barMode_ == 2 && replF_.Hit(pt)) ? &replF_ : nullptr;
        if (f) {
            barFocus_ = f == &findF_ ? 1 : 2;
            findF_.focused = barFocus_ == 1;
            replF_.focused = barFocus_ == 2;
            if (msg == WM_LBUTTONDBLCLK) f->SelectAll(); else f->MouseAt(pt, true, (wp & MK_SHIFT) != 0);
        }
        win->Invalidate();
        return true;
    }
    if (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON) && barFocus_) {
        (barFocus_ == 2 ? replF_ : findF_).MouseAt(pt, false, false);
        win->Invalidate();
        return true;
    }
    if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) { win->Invalidate(); return ui::InRect(barRect_, pt); }
    return ui::InRect(barRect_, pt);
}

bool TextArea::BarKey(UINT vk, bool ctrl, bool shift) {
    if (vk == VK_ESCAPE) { CloseBar(); return true; }
    if (!barFocus_) return false;
    if (vk == VK_TAB && barMode_ == 2) {
        barFocus_ = barFocus_ == 1 ? 2 : 1;
        findF_.focused = barFocus_ == 1; replF_.focused = barFocus_ == 2;
        (barFocus_ == 1 ? findF_ : replF_).SelectAll();
        win->Invalidate();
        return true;
    }
    if (vk == VK_RETURN) {
        if (barMode_ == 3) { GoToLine(_wtoi(findF_.text.c_str())); CloseBar(); return true; }
        if (barFocus_ == 2 && !readOnly) {
            // replace the current match (if the selection is one) and move on
            TPos sa = std::min(caret_, anchor_), sb = std::max(caret_, anchor_);
            if (sa.line == sb.line && sb.col - sa.col == (int)findF_.text.size() && MatchAt(lines_[sa.line], sa.col)) {
                CloseGroup();
                TPos end = Replace(sa, sb, replF_.text, kKindOther, L"Replace");
                caret_ = anchor_ = end;
                CloseGroup();
            }
            FindNext(1);
            return true;
        }
        FindNext(shift ? -1 : 1);
        return true;
    }
    if (vk == VK_UP || vk == VK_DOWN) { if (barMode_ != 3) FindNext(vk == VK_UP ? -1 : 1); return true; }
    TextField& f = barFocus_ == 2 ? replF_ : findF_;
    bool changed = false;
    bool used = f.Key(vk, ctrl, shift, win->Hwnd(), &changed);
    if (changed && barFocus_ == 1) BarChanged();
    win->Invalidate();
    if (used) return true;
    // printable keys belong to the field (the character arrives as WM_CHAR)
    return !ctrl && ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') || vk == VK_SPACE || (vk >= VK_OEM_1 && vk <= VK_OEM_8) ||
                     (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE));
}

} // namespace glimpse::edit::doc
