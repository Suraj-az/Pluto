// Text file loading: bounded read, encoding detection, decoding, line index, JSON pretty-printing.
#include "doc_common.h"
#include <algorithm>
#include <cstring>

namespace glimpse {
namespace docs {

std::wstring FormatCount(uint64_t n) {
    static std::wstring sep = [] {
        wchar_t buf[8]{};
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_STHOUSAND, buf, 8) > 0 && buf[0]) {
            // A plain space would let the title bar wrap/ellipsize mid-number; use a narrow NBSP.
            if (buf[0] == L' ' || buf[0] == 0xA0) return std::wstring(1, wchar_t(0x202F));
            return std::wstring(buf);
        }
        return std::wstring(L",");
    }();
    std::wstring digits = std::to_wstring(n), out;
    int c = 0;
    for (size_t i = digits.size(); i-- > 0;) {
        out.insert(out.begin(), digits[i]);
        if (++c % 3 == 0 && i > 0) out.insert(0, sep);
    }
    return out;
}

D2D1_COLOR_F Hex(uint32_t rgb, float a) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}

bool CopyTextToClipboard(HWND owner, const std::wstring& text) {
    if (wchar_t v[4]; GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4)) {   // tests leave the clipboard alone
        printf("copied = %s\n", WideToUtf8(text).c_str());
        fflush(stdout);
        return true;
    }
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (g) {
        void* p = GlobalLock(g);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(g);
            ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
        }
        if (!ok) GlobalFree(g);
    }
    CloseClipboard();
    return ok;
}

std::wstring_view TextBuf::Line(size_t i) const {
    uint32_t a = starts[i], b = starts[i + 1];
    if (b > a && text[b - 1] == L'\n') { --b; if (b > a && text[b - 1] == L'\r') --b; }
    else if (b > a && text[b - 1] == L'\r') --b;
    return std::wstring_view(text.data() + a, b - a);
}

// Valid UTF-8? An incomplete sequence at the very end is accepted when the data was truncated.
bool IsValidUtf8(const char* text, size_t n, bool truncated, size_t* validLen) {
    const unsigned char* p = (const unsigned char*)text;
    size_t i = 0;
    while (i < n) {
        // ASCII fast path, 8 bytes at a time
        while (i + 8 <= n) {
            uint64_t v; memcpy(&v, p + i, 8);
            if (v & 0x8080808080808080ull) break;
            i += 8;
        }
        if (i >= n) break;
        unsigned char c = p[i];
        if (c < 0x80) { ++i; continue; }
        int len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!len || (len == 2 && c < 0xC2) || (len == 4 && c > 0xF4)) return false;
        if (i + len > n) {
            if (!truncated) return false;
            for (size_t k = i + 1; k < n; ++k) if ((p[k] & 0xC0) != 0x80) return false;
            *validLen = i;
            return true;
        }
        for (int k = 1; k < len; ++k) if ((p[i + k] & 0xC0) != 0x80) return false;
        if (len == 3) {
            unsigned cp = ((c & 0x0F) << 12) | ((p[i + 1] & 0x3F) << 6);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        } else if (len == 4) {
            unsigned cp = ((c & 0x07) << 18) | ((p[i + 1] & 0x3F) << 12);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
        }
        i += len;
    }
    *validLen = n;
    return true;
}

namespace {
std::wstring CodePageName(UINT cp) {
    switch (cp) {
    case 437: return L"OEM 437";
    case 1250: case 1251: case 1252: case 1253: case 1254: case 1255: case 1256: case 1257: case 1258:
        return Format(L"Windows-%u", cp);
    case 932: return L"Shift-JIS";
    case 936: return L"GBK";
    case 949: return L"EUC-KR";
    case 950: return L"Big5";
    default: return Format(L"Code page %u", cp);
    }
}

} // namespace

bool DecodeText(const char* p, size_t n, UINT cp, std::wstring& out) {
    out.clear();
    if (!n) return true;
    int len = MultiByteToWideChar(cp, 0, p, (int)n, nullptr, 0);
    if (len <= 0) return false;
    out.resize(len);
    MultiByteToWideChar(cp, 0, p, (int)n, out.data(), len);
    return true;
}

size_t WholeChars(UINT cp, const char* p, size_t n) {
    CPINFO info{};
    if (cp == CP_ACP) cp = AnsiCodePage();
    if (!GetCPInfo(cp, &info) || info.MaxCharSize != 2) return n;
    size_t i = n;
    while (i && p[i - 1] != '\n') --i;
    while (i < n) {
        if (!IsDBCSLeadByteEx(cp, BYTE(p[i]))) ++i;
        else if (i + 1 == n) return i;
        else i += 2;
    }
    return n;
}

void BuildLineIndex(TextBuf& b) {
    b.starts.clear();
    b.lineNo.clear();
    b.maxLen = 0;
    IndexLines(b, 0, 0, 0);
}

void IndexLines(TextBuf& b, size_t keep, uint32_t lineStart, uint32_t logical) {
    b.starts.resize(keep);
    const wchar_t* s = b.text.data();
    const uint32_t n = (uint32_t)b.text.size();
    b.starts.reserve(keep + (n - lineStart) / 40 + 16);
    const uint32_t kept = logical;
    bool chunked = false;
    std::vector<uint32_t> chunkLines;   // entries that are continuation chunks (rare)
    auto endLine = [&](uint32_t end) {
        // [lineStart, end) without the line break
        uint32_t len = end - lineStart;
        ++logical;
        if (len <= kMaxChunk) {
            b.starts.push_back(lineStart);
            b.maxLen = std::max(b.maxLen, len);
        } else {
            chunked = true;
            for (uint32_t a = lineStart; a < end;) {
                if (a != lineStart) chunkLines.push_back((uint32_t)b.starts.size());
                b.starts.push_back(a);
                a += kMaxChunk;
                if (a >= end) break;
                // Not in the middle of a word when there is a gap near, and never inside a character.
                uint32_t gap = a;
                while (gap > a - 256 && IsWordChar(s[gap - 1])) --gap;
                if (gap > a - 256) a = gap;
                else if (IS_LOW_SURROGATE(s[a])) --a;
            }
            b.maxLen = std::max(b.maxLen, kMaxChunk);
        }
    };
    uint32_t tabs = 0, maxTabsLen = 0;
    for (uint32_t i = lineStart; i < n; ++i) {
        wchar_t c = s[i];
        if (c > L'\r') continue;
        if (c == L'\t') { ++tabs; continue; }
        if (c == L'\n' || c == L'\r') {
            uint32_t end = i;
            if (c == L'\r' && i + 1 < n && s[i + 1] == L'\n') ++i;
            if (tabs) { maxTabsLen = std::max(maxTabsLen, end - lineStart + tabs * 3); tabs = 0; }
            endLine(end);
            lineStart = i + 1;
        }
    }
    // Last line without a break. A file ending in a break gets no phantom empty line.
    if (lineStart < n || n == 0) endLine(n);
    b.maxLen = std::max(b.maxLen, std::min(maxTabsLen, kMaxChunk));
    b.starts.push_back(n);
    b.logicalLines = logical;
    if (chunked || !b.lineNo.empty()) {
        if (b.lineNo.empty()) for (size_t i = 0; i < keep; ++i) b.lineNo.push_back(uint32_t(i + 1));
        b.lineNo.resize(b.starts.size() - 1);
        uint32_t ln = kept;
        size_t ci = 0;
        for (size_t i = keep; i < b.lineNo.size(); ++i) {
            if (ci < chunkLines.size() && chunkLines[ci] == i) { b.lineNo[i] = 0; ++ci; }
            else b.lineNo[i] = ++ln;
        }
    }
}

bool SameSource(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow &&
           a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
           CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
}

bool LoadText(const std::wstring& path, uint64_t capBytes, LoadMode mode, UINT fallbackCp, TextBuf& out,
              std::wstring& err, const std::function<bool()>& cancelled, const TextPart* part) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = Format(L"cannot open (error %u)", GetLastError()); return false; }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) { CloseHandle(h); err = L"cannot read file size"; return false; }
    GetFileInformationByHandle(h, &out.source);
    out.fileSize = (uint64_t)sz.QuadPart;
    uint64_t at = !part ? 0 : part->last ? (out.fileSize > capBytes ? out.fileSize - capBytes : 0) : std::min(part->from, out.fileSize);
    if (at < 4096 && (!part || !part->exact)) { capBytes += at; at = 0; }
    if (!at && part && part->to) capBytes = std::min(capBytes, part->to);
    uint64_t want = std::min<uint64_t>(at ? 4096 : out.fileSize, capBytes);   // from the middle: the first bytes tell the encoding
    out.truncated = want < out.fileSize;
    std::string raw;
    raw.resize((size_t)want);
    size_t got = 0;
    // Read the head first: binary files are rejected after 4 KB instead of after 8 MB.
    while (got < raw.size()) {
        if (cancelled && cancelled()) { CloseHandle(h); err = L"cancelled"; return false; }
        DWORD chunk = (DWORD)std::min<size_t>(raw.size() - got, got == 0 ? 4096 : (4u << 20)), rd = 0;
        if (!ReadFile(h, raw.data() + got, chunk, &rd, nullptr) || rd == 0) break;
        got += rd;
        if (got == rd) {
            // first block: binary check before reading the rest
            size_t head = std::min<size_t>(got, 4096);
            const unsigned char* p = (const unsigned char*)raw.data();
            bool bom16 = head >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) || (p[0] == 0xFE && p[1] == 0xFF));
            if (!bom16) {
                size_t zeroEven = 0, zeroOdd = 0;
                for (size_t i = 0; i + 1 < head; i += 2) { zeroEven += p[i] == 0; zeroOdd += p[i + 1] == 0; }
                bool utf16ish = head >= 16 && ((zeroOdd > head / 2 * 0.3 && zeroEven < head / 2 * 0.02) ||
                                               (zeroEven > head / 2 * 0.3 && zeroOdd < head / 2 * 0.02));
                if (!utf16ish && memchr(p, 0, head)) { CloseHandle(h); err = L"binary data"; return false; }
                if (mode == LoadMode::Sniff && !utf16ish) {
                    size_t ctl = 0;
                    for (size_t i = 0; i < head; ++i) {
                        unsigned char c = p[i];
                        if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != 0x1B) || c == 0x7F) ++ctl;
                    }
                    if (ctl * 100 > head) { CloseHandle(h); err = L"binary data (control characters)"; return false; }
                }
            }
            if (cancelled && cancelled()) { CloseHandle(h); err = L"cancelled"; return false; }
        }
    }
    raw.resize(got);
    out.head = raw.substr(0, 1024);
    const unsigned char* p = (const unsigned char*)raw.data();
    size_t n = raw.size();
    enum { Unknown, Bom8, Bom16LE, Bom16BE, Le, Be } first = Unknown;
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) first = Bom8;
    else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) first = Bom16LE;
    else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) first = Bom16BE;
    else {
        size_t head = std::min<size_t>(n, 4096), zeroEven = 0, zeroOdd = 0;
        for (size_t i = 0; i + 1 < head; i += 2) { zeroEven += p[i] == 0; zeroOdd += p[i + 1] == 0; }
        if (head >= 16 && zeroOdd > head / 2 * 0.3 && zeroEven < head / 2 * 0.02) first = Le;
        else if (head >= 16 && zeroEven > head / 2 * 0.3 && zeroOdd < head / 2 * 0.02) first = Be;
    }
    const bool wide = first >= Bom16LE;
    const size_t stride = wide ? 2 : 1;
    const bool big = first == Bom16BE || first == Be;
    auto unit = [&](size_t i, char c) {
        return i + stride <= raw.size() && (!wide ? raw[i] == c :
            !(i & 1) && raw[i + big] == c && !raw[i + !big]);
    };
    auto lineEnd = [&](size_t i) {
        // Keep CRLF together, even when the read buffer ends on CR.
        return unit(i, '\n') || (unit(i, '\r') && i + stride < raw.size() && !unit(i + stride, '\n'));
    };
    if (at) {
        if (wide) at &= ~uint64_t(1);
        const uint64_t to = std::min(part->to > at ? std::min(part->to, at + capBytes) : at + capBytes, out.fileSize);
        LARGE_INTEGER pos;
        pos.QuadPart = LONGLONG(at);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) { CloseHandle(h); err = L"seek failed"; return false; }
        raw.resize(size_t(to - at));
        got = 0;
        while (got < raw.size()) {
            DWORD rd = 0;
            if (!ReadFile(h, raw.data() + got, (DWORD)std::min<size_t>(raw.size() - got, 4u << 20), &rd, nullptr) || rd == 0) break;
            got += rd;
            if (cancelled && cancelled()) break;
        }
        raw.resize(got);
        if (!part->exact) {   // from the next line on, else from the next character
            size_t skip = 0;
            const size_t look = std::min<size_t>(raw.size(), 64u << 10);
            for (size_t i = 0; i < look && !skip; i += stride)
                if (lineEnd(i) && i + stride < raw.size()) skip = i + stride;
            if (!skip && wide && raw.size() >= 2 && (BYTE(raw[!big]) & 0xfc) == 0xdc) skip = 2;
            if (!skip && !wide) while (skip < 3 && skip < raw.size() && (raw[skip] & 0xC0) == 0x80) ++skip;
            raw.erase(0, skip);
            at += skip;
        }
        first = first == Bom16LE || first == Le ? Le : first == Bom16BE || first == Be ? Be : Unknown;
        out.linesBefore = -1;
    }
    CloseHandle(h);
    if (part && at + raw.size() < out.fileSize) {   // up to the end of a line
        if (raw.size() > stride && unit(raw.size() - stride, '\r')) raw.resize(raw.size() - stride);
        for (size_t i = raw.size(), low = raw.size() > (64u << 10) ? raw.size() - (64u << 10) : 0; i-- > low;)
            if (lineEnd(i)) { raw.resize(i + (wide ? 2 : 1)); break; }
    }
    out.begin = at;
    out.truncated = at || at + raw.size() < out.fileSize;
    if (cancelled && cancelled()) { err = L"cancelled"; return false; }

    p = (const unsigned char*)raw.data();
    n = raw.size();
    size_t used = n;   // whole characters
    auto decode16 = [&](size_t off, bool be) {
        size_t cnt = (n - off) / 2;
        used = off + cnt * 2;
        out.kind = be ? TextBuf::Utf16BE : TextBuf::Utf16LE;
        out.text.resize(cnt);
        memcpy(out.text.data(), p + off, cnt * 2);
        if (be) for (auto& c : out.text) c = wchar_t((c >> 8) | (c << 8));
        // a truncated read may end in the middle of a surrogate pair
        if (!out.text.empty() && IS_HIGH_SURROGATE(out.text.back())) { out.text.pop_back(); used -= 2; }
    };
    if (first == Bom8) {
        size_t valid = n - 3;
        if (IsValidUtf8(raw.data() + 3, n - 3, true, &valid)) used = valid + 3; else valid = n - 3;
        DecodeText(raw.data() + 3, valid, CP_UTF8, out.text);
        out.encoding = L"UTF-8 BOM";
        out.bom = L"UTF-8 (EF BB BF)";
    } else if (first == Bom16LE) {
        decode16(2, false); out.encoding = L"UTF-16 LE"; out.bom = L"UTF-16 LE (FF FE)";
    } else if (first == Bom16BE) {
        decode16(2, true); out.encoding = L"UTF-16 BE"; out.bom = L"UTF-16 BE (FE FF)";
    } else {
        if (first == Le) { decode16(0, false); out.encoding = L"UTF-16 LE"; }
        else if (first == Be) { decode16(0, true); out.encoding = L"UTF-16 BE"; }
        else {
            // A program may be writing the last character right now: half of one is fine when there are whole ones before it.
            size_t valid = n;
            bool ok = IsValidUtf8(raw.data(), n, true, &valid);
            if (ok && valid < n && !out.truncated && std::none_of(raw.begin(), raw.begin() + valid, [](char c) { return c & 0x80; })) { ok = false; out.splitEnd = true; }
            if (ok) {
                used = valid;
                DecodeText(raw.data(), valid, CP_UTF8, out.text);
                out.encoding = L"UTF-8";
            } else {
                UINT cp = fallbackCp == CP_ACP ? AnsiCodePage() : fallbackCp;
                out.kind = TextBuf::Ansi;
                out.cp = cp;
                if (WholeChars(cp, raw.data(), n) < n) out.splitEnd = true;
                if (!DecodeText(raw.data(), n, cp, out.text)) { err = L"cannot decode text"; return false; }
                out.encoding = CodePageName(cp);
            }
        }
    }
    out.end = at + used;
    out.bytesRead = used;
    out.tail = raw.substr(used - std::min<size_t>(used, 4096), std::min<size_t>(used, 4096));
    std::string().swap(raw);
    if (cancelled && cancelled()) { err = L"cancelled"; return false; }
    BuildLineIndex(out);
    return true;
}

// ---------------------------------------------------------------- JSON pretty printer
bool PrettyJson(const std::wstring& in, std::wstring& out) {
    size_t i = 0, n = in.size();
    while (i < n && iswspace(in[i])) ++i;
    if (i >= n || (in[i] != L'{' && in[i] != L'[')) return false;
    out.clear();
    out.reserve(n + n / 3);
    int depth = 0;
    auto newline = [&] { out += L'\n'; out.append(size_t(std::min(depth, 60)) * 2, L' '); };   // deeper ones stay in line
    for (; i < n; ++i) {
        if (out.size() > (48u << 20)) return false;   // mostly indentation: better as it is
        wchar_t c = in[i];
        switch (c) {
        case L'"': {
            size_t j = i + 1;
            while (j < n && in[j] != L'"') { if (in[j] == L'\\') ++j; ++j; }
            if (j >= n) j = n - 1;
            out.append(in, i, j - i + 1);
            i = j;
            break;
        }
        case L'{': case L'[': {
            // keep empty containers compact
            size_t j = i + 1;
            while (j < n && iswspace(in[j])) ++j;
            if (j < n && (in[j] == L'}' || in[j] == L']')) { out += c; out += in[j]; i = j; break; }
            out += c; ++depth; newline();
            break;
        }
        case L'}': case L']':
            depth = std::max(0, depth - 1); newline(); out += c;
            break;
        case L',':
            out += c; newline();
            break;
        case L':':
            out += L": ";
            break;
        case L' ': case L'\t': case L'\r': case L'\n':
            break;
        default:
            out += c;
        }
    }
    return true;
}

TextStats CountText(const TextBuf& b) {
    TextStats st = CountText(std::wstring_view(b.text));
    st.lines = b.logicalLines;
    return st;
}

void TextStats::Add(const TextStats& n) {
    words += n.words; chars += n.chars; crlf += n.crlf; lf += n.lf; cr += n.cr;
    blank += n.blank; trailing += n.trailing; tabIndent += n.tabIndent; spaceIndent += n.spaceIndent; mixedIndent += n.mixedIndent;
    if (n.longest > longest) { longest = n.longest; longestLine = rows + n.longestLine; }
    if (!indentStep) indentStep = n.indentStep;
    rows += n.rows;
}

TextStats CountText(std::wstring_view t) {
    TextStats st;
    bool inWord = false;
    // 2.2 per-line facts: length, leading indentation, trailing white space.
    uint64_t lineLen = 0, lineNo = 1;
    bool lead = true, tabs = false, spaces = false, anyText = false;
    wchar_t last = 0;
    int leadSpaces = 0, prevSpaces = 0;
    uint64_t steps[9] = {};   // how often the space indentation changes by 1..8
    auto endLine = [&] {
        if (lineLen > st.longest) { st.longest = lineLen; st.longestLine = lineNo; }
        if (!anyText) ++st.blank;
        else {
            if (last == L' ' || last == L'\t') ++st.trailing;
            if (tabs && spaces) ++st.mixedIndent;
            else if (tabs) ++st.tabIndent;
            else if (spaces) ++st.spaceIndent;
            if (!tabs) {
                int d = std::abs(leadSpaces - prevSpaces);
                if (d >= 1 && d <= 8) ++steps[d];
                prevSpaces = leadSpaces;
            }
        }
        ++lineNo;
        lineLen = 0; lead = true; tabs = spaces = anyText = false; last = 0; leadSpaces = 0;
    };
    for (size_t i = 0; i < t.size(); ++i) {
        wchar_t c = t[i];
        if (c == L'\r') {
            if (i + 1 < t.size() && t[i + 1] == L'\n') { ++st.crlf; ++i; }
            else ++st.cr;
            inWord = false;
            endLine();
            continue;
        }
        if (c == L'\n') { ++st.lf; inWord = false; endLine(); continue; }
        if (c < 0xDC00 || c > 0xDFFF) { ++st.chars; ++lineLen; }   // a surrogate pair is one character
        bool space = iswspace(c) != 0;
        if (!space && !inWord) ++st.words;
        inWord = !space;
        if (lead) {
            if (c == L'\t') tabs = true;
            else if (c == L' ') { spaces = true; ++leadSpaces; }
            else lead = false;
        }
        if (!space) anyText = true;
        last = c;
    }
    if (lineLen || anyText) endLine();
    st.rows = lineNo - 1;
    uint64_t best = 0;
    for (int d = 1; d <= 8; ++d) if (steps[d] > best) { best = steps[d]; st.indentStep = d; }
    return st;
}

std::wstring PartName(const TextBuf& b) {
    const std::wstring size = FormatSize(b.bytesRead) + L" of " + FormatSize(b.fileSize);
    if (!b.begin) return L"first " + size;
    if (b.end + 4 > b.fileSize) return L"last " + size;
    return FormatSize(b.bytesRead) + L" after the first " + FormatSize(b.begin) + L" of " + FormatSize(b.fileSize);
}

InfoSection TextAdvancedInfo(const TextBuf& b, const TextStats& st) {
    InfoSection s{L"Text details", {}, true};
    s.rows.push_back({L"Byte order mark", b.bom.empty() ? L"None" : b.bom});
    if (st.longest) s.rows.push_back({L"Longest line", FormatCount(st.longest) + L" characters (line " + FormatCount(st.longestLine) + L")"});
    std::wstring ind;
    uint64_t indented = st.tabIndent + st.spaceIndent + st.mixedIndent;
    if (!indented) ind = L"None";
    else if (st.spaceIndent >= st.tabIndent) ind = st.indentStep ? Format(L"Spaces (%d)", st.indentStep) : L"Spaces";
    else ind = L"Tabs";
    if (st.tabIndent && st.spaceIndent) ind += L" · " + FormatCount(st.tabIndent) + L" lines with tabs, " + FormatCount(st.spaceIndent) + L" with spaces";
    if (st.mixedIndent) ind += L" · " + FormatCount(st.mixedIndent) + L" lines mix both";
    s.rows.push_back({L"Indentation", ind});
    s.rows.push_back({L"Blank lines", FormatCount(st.blank)});
    s.rows.push_back({L"Trailing white space", st.trailing ? FormatCount(st.trailing) + L" lines" : L"None"});
    if (b.truncated) s.rows.push_back({L"Counted", L"The " + PartName(b)});
    return s;
}

InfoSection TextInfo(const TextBuf& b, const TextStats& st, const wchar_t* kind) {
    InfoSection s{L"Text", {}};
    if (kind && *kind) s.rows.push_back({L"Type", kind});
    s.rows.push_back({L"Encoding", b.encoding});
    std::wstring le;
    auto add = [&](uint64_t n, const wchar_t* name) {
        if (!n) return;
        if (!le.empty()) le += L" + ";
        le += name;
    };
    add(st.crlf, L"Windows (CRLF)");
    add(st.lf, L"Unix (LF)");
    add(st.cr, L"classic Mac (CR)");
    if ((st.crlf != 0) + (st.lf != 0) + (st.cr != 0) > 1) le = L"Mixed: " + le;
    s.rows.push_back({L"Line endings", le.empty() ? L"None (single line)" : le});
    s.rows.push_back({L"Lines", FormatCount(st.lines)});
    s.rows.push_back({L"Words", FormatCount(st.words)});
    s.rows.push_back({L"Characters", FormatCount(st.chars)});
    if (b.truncated)
        s.rows.push_back({L"Counted", L"The " + PartName(b) + L" (preview limit)"});
    return s;
}

} // namespace docs
} // namespace glimpse
