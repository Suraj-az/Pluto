// Text that grows while it is shown (logs): what was added is read and joined to what is there, and the front goes when it gets long.
#include "doc_common.h"
#include <algorithm>
#include <cstring>

namespace glimpse {
namespace docs {
namespace {

struct Handle {
    HANDLE h;
    explicit Handle(const std::wstring& path)
        : h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Read(uint64_t at, size_t n, std::string& out) const {   // all of it, or false
        out.resize(n);
        LARGE_INTEGER p;
        p.QuadPart = LONGLONG(at);
        if (!SetFilePointerEx(h, p, nullptr, FILE_BEGIN)) return false;
        for (size_t got = 0; got < n;) {
            DWORD rd = 0;
            if (!ReadFile(h, out.data() + got, DWORD(std::min<size_t>(n - got, 4u << 20)), &rd, nullptr) || !rd) return false;
            got += rd;
        }
        return true;
    }
};

uint64_t BytesOf(const TextBuf& b, std::wstring_view t) {
    if (b.kind == TextBuf::Utf16LE || b.kind == TextBuf::Utf16BE) return t.size() * 2;
    return uint64_t(std::max(0, WideCharToMultiByte(b.kind == TextBuf::Utf8 ? CP_UTF8 : b.cp, 0, t.data(), int(t.size()), nullptr, 0, nullptr, nullptr)));
}

} // namespace

Growth ReadGrowth(const std::wstring& path, const TextBuf& old, uint64_t most, size_t keepChars, TextBuf& out, size_t& dropped) {
    dropped = 0;
    const Handle f(path);
    if (f.h == INVALID_HANDLE_VALUE) return Growth::None;   // for a moment, or it was deleted: what is shown stays
    LARGE_INTEGER size{};
    GetFileSizeEx(f.h, &size);
    const uint64_t now = uint64_t(size.QuadPart);
    if (now < old.end || old.end < 4 || old.splitEnd) return Growth::Replaced;
    if (now == old.end) return Growth::None;
    if (now - old.end > most) return Growth::TooMuch;
    // The same file? What was at its beginning and before the new part has to be there still.
    std::string raw;
    if (!f.Read(0, old.head.size(), raw) || raw != old.head) return Growth::Replaced;
    if (!f.Read(old.end - old.tail.size(), size_t(now - old.end) + old.tail.size(), raw)) return Growth::None;
    if (memcmp(raw.data(), old.tail.data(), old.tail.size())) return Growth::Replaced;

    const char* p = raw.data() + old.tail.size();
    size_t n = raw.size() - old.tail.size();
    std::wstring more;
    if (old.kind == TextBuf::Utf8) {
        size_t whole = n;
        if (!IsValidUtf8(p, n, true, &whole)) return Growth::Replaced;   // another encoding from here on: look at all of it again
        DecodeText(p, n = whole, CP_UTF8, more);
    } else if (old.kind == TextBuf::Ansi) {
        DecodeText(p, n = WholeChars(old.cp, p, n), old.cp, more);
    } else {
        n &= ~size_t(1);
        more.resize(n / 2);
        memcpy(more.data(), p, n);
        if (old.kind == TextBuf::Utf16BE) for (auto& c : more) c = wchar_t((c >> 8) | (c << 8));
        if (!more.empty() && IS_HIGH_SURROGATE(more.back())) { more.pop_back(); n -= 2; }
    }
    if (!n) return Growth::None;   // half a character

    // The old last line may go on in the new text.
    size_t keep = old.Count();
    if (keep) --keep;
    while (keep && !old.lineNo.empty() && !old.lineNo[keep]) --keep;
    size_t from = 0;
    if (keepChars && old.text.size() + more.size() > keepChars + keepChars / 2) {
        const size_t cut = old.text.size() + more.size() - keepChars;
        from = size_t(std::lower_bound(old.starts.begin(), old.starts.begin() + keep, uint32_t(std::min<size_t>(cut, UINT32_MAX))) - old.starts.begin());
        while (from < keep && !old.lineNo.empty() && !old.lineNo[from]) ++from;
    }
    const uint32_t cut = from ? old.starts[from] : 0;
    out.text.reserve(old.text.size() - cut + more.size());
    out.text.assign(old.text, cut);
    out.text += more;
    out.starts.assign(old.starts.begin() + from, old.starts.begin() + keep);
    for (auto& s : out.starts) s -= cut;
    const uint32_t gone = from ? old.LineNumber(from) - 1 : 0;
    if (!old.lineNo.empty()) {
        out.lineNo.assign(old.lineNo.begin() + from, old.lineNo.begin() + keep);
        for (auto& l : out.lineNo) if (l) l -= gone;
    }
    out.maxLen = old.maxLen;
    IndexLines(out, keep - from, keep < old.Count() ? old.starts[keep] - cut : 0, keep < old.Count() ? old.LineNumber(keep) - 1 - gone : 0);
    GetFileInformationByHandle(f.h, &out.source);
    out.encoding = old.encoding; out.bom = old.bom; out.kind = old.kind; out.cp = old.cp; out.head = old.head;
    out.begin = cut ? old.begin + BytesOf(old, std::wstring_view(old.text).substr(0, cut)) + (old.begin ? 0 : old.bom.empty() ? 0 : old.kind == TextBuf::Utf8 ? 3 : 2) : old.begin;
    out.end = old.end + n;
    out.fileSize = now;
    out.bytesRead = out.end - out.begin;
    out.truncated = out.begin > 0;
    raw.resize(old.tail.size() + n);
    out.tail = raw.substr(raw.size() - std::min<size_t>(raw.size(), 4096));
    dropped = from;
    return Growth::More;
}

int64_t CountLinesBefore(const std::wstring& path, const TextBuf& b, std::vector<LineCheckpoint>& index,
                         const std::function<bool()>& stop) {
    const Handle f(path);
    BY_HANDLE_FILE_INFORMATION source{};
    if (f.h == INVALID_HANDLE_VALUE || b.begin > (8ull << 30) ||
        !GetFileInformationByHandle(f.h, &source) || !SameSource(source, b.source)) return -1;
    const double until = NowMs() + 15000;
    const bool wide = b.kind == TextBuf::Utf16LE || b.kind == TextBuf::Utf16BE;
    const bool be = b.kind == TextBuf::Utf16BE;
    constexpr uint64_t stride = 1u << 20;
    LineCheckpoint pos{0, 0, false};
    for (auto& point : index) {
        if (point.offset > b.begin) break;
        pos = point;
    }
    std::string raw;
    while (pos.offset < b.begin) {
        if (stop() || NowMs() > until || !f.Read(pos.offset, size_t(std::min(stride, b.begin - pos.offset)), raw)) return -1;
        // Count CR, LF and CRLF once. The CR may be in the previous block.
        if (!wide) {
            // Use the vectorized byte count for the common LF-only case.
            const auto* end = raw.data() + raw.size();
            pos.breaks += std::count(raw.begin(), raw.end(), '\n');
            if (pos.afterCR && raw.front() == '\n') --pos.breaks;
            for (const char* p = raw.data(); p != end;) {
                p = static_cast<const char*>(memchr(p, '\r', end - p));
                if (!p) break;
                if (++p == end || *p != '\n') ++pos.breaks;
            }
            pos.afterCR = raw.back() == '\r';
        } else {
            for (size_t i = 0; i + 1 < raw.size(); i += 2) {
                const char c = raw[i + !be] != 0 ? 0 : raw[i + be];
                pos.breaks += c == '\r' || (c == '\n' && !pos.afterCR);
                pos.afterCR = c == '\r';
            }
        }
        pos.offset += raw.size();
        if (!(pos.offset % stride) && (index.empty() || index.back().offset < pos.offset))
            index.push_back(pos);
    }
    return pos.breaks;
}

} // namespace docs
} // namespace glimpse
