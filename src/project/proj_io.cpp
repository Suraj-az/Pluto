#include "proj_io.h"
#include <algorithm>
#include <cstring>

namespace glimpse::proj {

// =============================================================== helpers
std::wstring W(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring r(size_t(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), r.data(), n);
    return r;
}

bool ReadFileRange(HANDLE h, uint64_t off, void* buf, size_t n) {
    auto* dst = static_cast<uint8_t*>(buf);
    while (n) {
        OVERLAPPED ov{};
        ov.Offset = DWORD(off);
        ov.OffsetHigh = DWORD(off >> 32);
        DWORD chunk = DWORD(std::min<size_t>(n, 1u << 30)), got = 0;
        if (!ReadFile(h, dst, chunk, &got, &ov) || got == 0) return false;
        dst += got;
        n -= got;
        off += got;
    }
    return true;
}

// =============================================================== inflate (streaming)
namespace {

// Single-level lookup table Huffman decoder: index = next maxLen bits (LSB first), entry = (len << 9) | symbol.
// 0 = invalid code. Table size is 1 << (longest code in this block), at most 32768 entries.
struct Huff {
    std::vector<uint16_t> tab;
    int maxLen = 0;
    bool Build(const uint8_t* lens, int n) {
        int count[16] = {};
        maxLen = 0;
        for (int i = 0; i < n; ++i) { count[lens[i]]++; maxLen = std::max<int>(maxLen, lens[i]); }
        count[0] = 0;
        int left = 1;
        for (int l = 1; l <= 15; ++l) { left <<= 1; left -= count[l]; if (left < 0) return false; }   // over-subscribed
        int next[16] = {};
        int code = 0;
        for (int l = 1; l <= 15; ++l) { code = (code + count[l - 1]) << 1; next[l] = code; }
        tab.assign(size_t(1) << maxLen, 0);
        for (int s = 0; s < n; ++s) {
            int l = lens[s];
            if (!l) continue;
            int c = next[l]++, r = 0;
            for (int i = 0; i < l; ++i) { r = (r << 1) | (c & 1); c >>= 1; }
            for (size_t k = size_t(r); k < tab.size(); k += size_t(1) << l) tab[k] = uint16_t((l << 9) | s);
        }
        return true;
    }
};

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

class Inflater {
public:
    // read: fills buf, returns bytes (0 = end of input). Output goes to sink in chunks of up to ~1 MB.
    Inflater(std::function<size_t(uint8_t*, size_t)> read, const Sink& sink, uint64_t maxOut)
        : read_(std::move(read)), sink_(sink), maxOut_(maxOut) {
        in_.resize(1 << 20);
        out_.resize(kHist + kChunk);
    }
    std::wstring err;
    bool stopped = false, capped = false;
    uint64_t produced = 0;

    // One raw DEFLATE stream. false on corrupt data / sink stop (check stopped / capped).
    bool Deflate() {
        for (;;) {
            uint32_t last = Bits(1), type = Bits(2);
            bool ok = type == 0 ? Stored() : type == 1 ? Fixed() : type == 2 ? Dynamic() : (err = L"bad block type", false);
            if (!ok) return false;
            if (Overrun()) { err = L"truncated data"; return false; }
            if (last) return true;
        }
    }
    bool Flush() {
        if (op_ > flushed_) {
            size_t n = op_ - flushed_;
            if (produced + n > maxOut_) { n = size_t(maxOut_ - produced); capped = true; }
            produced += n;
            if (n && !sink_(reinterpret_cast<const char*>(out_.data() + flushed_), n)) stopped = true;
            flushed_ = op_;
            if (capped) stopped = true;
        }
        return !stopped;
    }
    // Byte-aligned helpers for the gzip framing.
    void AlignByte() { Drop(cnt_ & 7); }
    uint32_t Byte() { return Bits(8); }
    bool AtEnd() { if (cnt_ >= 8) return false; return !Fill(); }
    bool Overrun() const { return pad_ * 8 > cnt_; }

private:
    static constexpr size_t kHist = 32768, kChunk = 1 << 20;

    bool Fill() {   // one more byte into the bit buffer; false at end of input (pads a zero)
        if (ip_ == il_) {
            il_ = read_ ? read_(in_.data(), in_.size()) : 0;
            ip_ = 0;
            if (!il_) { ++pad_; cnt_ += 8; return false; }
        }
        buf_ |= uint64_t(in_[ip_++]) << cnt_;
        cnt_ += 8;
        return true;
    }
    void Need(int n) { while (cnt_ < n) Fill(); }
    uint32_t Bits(int n) {
        if (!n) return 0;
        Need(n);
        uint32_t v = uint32_t(buf_ & ((uint64_t(1) << n) - 1));
        Drop(n);
        return v;
    }
    void Drop(int n) { buf_ >>= n; cnt_ -= n; }
    int Decode(const Huff& h) {
        if (!h.maxLen) return -1;
        Need(h.maxLen);
        uint16_t e = h.tab[size_t(buf_ & ((uint64_t(1) << h.maxLen) - 1))];
        if (!e) return -1;
        Drop(e >> 9);
        return e & 511;
    }
    // Room for one more match (258 bytes): flush + slide the window, keeping 32 KB of history.
    bool Room() {
        if (out_.size() - op_ >= 258) return true;
        if (!Flush()) return false;
        std::memmove(out_.data(), out_.data() + op_ - kHist, kHist);
        op_ = flushed_ = kHist;
        base_ = true;
        return true;
    }
    bool Codes(const Huff& lit, const Huff& dist) {
        for (;;) {
            if (!Room()) return false;
            int sym = Decode(lit);
            if (sym < 0 || Overrun()) { err = L"corrupt data"; return false; }
            if (sym < 256) { out_[op_++] = uint8_t(sym); continue; }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) { err = L"bad length"; return false; }
            size_t len = kLenBase[sym] + Bits(kLenExtra[sym]);
            int ds = Decode(dist);
            if (ds < 0 || ds >= 30) { err = L"bad distance"; return false; }
            size_t d = kDistBase[ds] + Bits(kDistExtra[ds]);
            if (d > op_) { err = L"distance too far"; return false; }
            uint8_t* o = out_.data() + op_;
            const uint8_t* s = o - d;
            for (size_t i = 0; i < len; ++i) o[i] = s[i];   // overlapping copy is the point
            op_ += len;
        }
    }
    bool Stored() {
        AlignByte();
        uint32_t len = Bits(16), nlen = Bits(16);
        if ((len ^ 0xFFFF) != nlen) { err = L"bad stored block"; return false; }
        while (len--) {
            if (!Room()) return false;
            out_[op_++] = uint8_t(Bits(8));
            if (Overrun()) { err = L"truncated stored block"; return false; }
        }
        return true;
    }
    bool Fixed() {
        if (!fixedLit_.maxLen) {
            uint8_t l[288];
            int s = 0;
            for (; s < 144; ++s) l[s] = 8;
            for (; s < 256; ++s) l[s] = 9;
            for (; s < 280; ++s) l[s] = 7;
            for (; s < 288; ++s) l[s] = 8;
            fixedLit_.Build(l, 288);
            for (s = 0; s < 30; ++s) l[s] = 5;
            fixedDist_.Build(l, 30);
        }
        return Codes(fixedLit_, fixedDist_);
    }
    bool Dynamic() {
        int nlen = int(Bits(5)) + 257, ndist = int(Bits(5)) + 1, ncode = int(Bits(4)) + 4;
        if (nlen > 286 || ndist > 30) { err = L"bad table sizes"; return false; }
        uint8_t lengths[320] = {};
        for (int i = 0; i < ncode; ++i) lengths[kOrder[i]] = uint8_t(Bits(3));
        Huff cl;
        if (!cl.Build(lengths, 19)) { err = L"bad code lengths"; return false; }
        std::memset(lengths, 0, sizeof lengths);
        int idx = 0;
        while (idx < nlen + ndist) {
            int sym = Decode(cl);
            if (sym < 0 || Overrun()) { err = L"bad code length code"; return false; }
            if (sym < 16) { lengths[idx++] = uint8_t(sym); continue; }
            uint8_t v = 0;
            int rep;
            if (sym == 16) {
                if (!idx) { err = L"repeat without length"; return false; }
                v = lengths[idx - 1];
                rep = 3 + int(Bits(2));
            } else if (sym == 17) rep = 3 + int(Bits(3));
            else rep = 11 + int(Bits(7));
            if (idx + rep > nlen + ndist) { err = L"too many lengths"; return false; }
            while (rep--) lengths[idx++] = v;
        }
        if (!lengths[256]) { err = L"no end-of-block code"; return false; }
        if (!lit_.Build(lengths, nlen) || !dist_.Build(lengths + nlen, ndist)) { err = L"bad Huffman tables"; return false; }
        return Codes(lit_, dist_);
    }

    std::function<size_t(uint8_t*, size_t)> read_;
    const Sink& sink_;
    uint64_t maxOut_;
    std::vector<uint8_t> in_, out_;
    size_t ip_ = 0, il_ = 0, op_ = 0, flushed_ = 0;
    uint64_t buf_ = 0;
    int cnt_ = 0, pad_ = 0;
    bool base_ = false;
    Huff lit_, dist_, fixedLit_, fixedDist_;
};

} // namespace

bool StreamGzipFile(const std::wstring& path, const Sink& sink, uint64_t maxOut, const Cancelled& cancelled,
                    std::wstring& err, uint64_t* produced, bool* capped) {
    if (produced) *produced = 0;
    if (capped) *capped = false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"cannot open the file"; return false; }
    uint8_t magic[2] = {};
    DWORD got = 0;
    ReadFile(h, magic, 2, &got, nullptr);
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    bool ok = true;
    if (got < 2 || magic[0] != 0x1f || magic[1] != 0x8b) {
        // Not gzip: pass the bytes through (uncompressed XML).
        std::vector<char> buf(1 << 20);
        uint64_t total = 0;
        for (;;) {
            if (cancelled && cancelled()) { err = L"cancelled"; ok = false; break; }
            DWORD n = 0;
            if (!ReadFile(h, buf.data(), DWORD(buf.size()), &n, nullptr) || !n) break;
            size_t take = size_t(std::min<uint64_t>(n, maxOut - total));
            total += take;
            if (!sink(buf.data(), take)) break;
            if (total >= maxOut) { if (capped) *capped = true; break; }
        }
        if (produced) *produced = total;
        CloseHandle(h);
        return ok;
    }
    // The read callback is where cancellation is noticed: it ends the input, which ends the stream.
    bool wasCancelled = false;
    auto read = [&](uint8_t* b, size_t n) -> size_t {
        if (cancelled && cancelled()) { wasCancelled = true; return 0; }
        DWORD r = 0;
        if (!ReadFile(h, b, DWORD(n), &r, nullptr)) return 0;
        return r;
    };
    Inflater inf(read, sink, maxOut);
    int members = 0;
    for (;;) {
        if (members && inf.AtEnd()) break;
        if (inf.Byte() != 0x1f || inf.Byte() != 0x8b) {
            if (!members) { err = L"not a gzip file"; ok = false; }
            break;   // trailing garbage after the last member: ignore
        }
        if (inf.Byte() != 8) { err = L"unknown gzip method"; ok = false; break; }
        uint32_t fl = inf.Byte();
        for (int i = 0; i < 6; ++i) inf.Byte();                                   // mtime, xfl, os
        if (fl & 4) { uint32_t xl = inf.Byte(); xl |= inf.Byte() << 8; while (xl--) inf.Byte(); }
        if (fl & 8) while (inf.Byte() && !inf.Overrun()) {}
        if (fl & 16) while (inf.Byte() && !inf.Overrun()) {}
        if (fl & 2) { inf.Byte(); inf.Byte(); }
        bool done = inf.Deflate();
        if (done) inf.Flush();
        if (inf.stopped) break;
        if (!done) {
            err = wasCancelled ? L"cancelled" : inf.err;
            ok = false;
            break;
        }
        inf.AlignByte();
        for (int i = 0; i < 8; ++i) inf.Byte();                                   // crc32, isize
        ++members;
    }
    if (produced) *produced = inf.produced;
    if (capped) *capped = inf.capped;
    if (wasCancelled) { err = L"cancelled"; ok = false; }
    CloseHandle(h);
    return ok;
}

bool InflateRaw(const uint8_t* src, size_t n, std::string& out, size_t maxOut) {
    size_t pos = 0;
    auto read = [&](uint8_t* b, size_t cap) -> size_t {
        size_t k = std::min(cap, n - pos);
        std::memcpy(b, src + pos, k);
        pos += k;
        return k;
    };
    Sink sink = [&](const char* p, size_t k) { out.append(p, k); return true; };
    Inflater inf(read, sink, maxOut);
    bool ok = inf.Deflate();
    inf.Flush();
    return ok && !inf.capped;
}

// =============================================================== XML
bool XmlPush::Feed(const char* p, size_t n) {
    const char* e = p + n;
    while (p < e && !bad_) {
        if (state_ == kText) {
            const char* lt = static_cast<const char*>(std::memchr(p, '<', size_t(e - p)));
            const char* stop = lt ? lt : e;
            if (stop > p) h_.Text(p, size_t(stop - p));
            if (!lt) return true;
            p = lt + 1;
            state_ = kTag;
            tag_.clear();
            quote_ = 0;
            bang_ = false;
            continue;
        }
        // In a tag: find the next '>' and track quotes on the way (a '>' inside an attribute value doesn't end it).
        const char* gt = static_cast<const char*>(std::memchr(p, '>', size_t(e - p)));
        const char* stop = gt ? gt : e;
        if (tag_.empty() && stop > p) bang_ = *p == '!';
        if (!bang_)
            for (const char* q = p; q < stop; ++q) {
                char c = *q;
                if (quote_) { if (c == quote_) quote_ = 0; }
                else if (c == '"' || c == '\'') quote_ = c;
            }
        if (tag_.size() + size_t(stop - p) > (256u << 20)) { bad_ = true; return false; }
        tag_.append(p, size_t(stop - p));
        if (!gt) return true;
        p = gt + 1;
        if (quote_) { tag_ += '>'; continue; }
        if (bang_) {
            // Comments end with "-->", CDATA with "]]>"; a '>' inside them is content.
            if (tag_.rfind("!--", 0) == 0 && (tag_.size() < 5 || tag_.compare(tag_.size() - 2, 2, "--") != 0)) { tag_ += '>'; continue; }
            if (tag_.rfind("![CDATA[", 0) == 0 && (tag_.size() < 10 || tag_.compare(tag_.size() - 2, 2, "]]") != 0)) { tag_ += '>'; continue; }
        }
        FinishTag();
        state_ = kText;
    }
    return !bad_;
}

void XmlPush::FinishTag() {
    const std::string& t = tag_;
    if (t.empty()) return;
    if (t[0] == '!') {
        if (t.rfind("![CDATA[", 0) == 0 && t.size() >= 10) h_.Text(t.data() + 8, t.size() - 10);
        return;   // comment / DOCTYPE
    }
    if (t[0] == '?') return;
    if (t[0] == '/') {
        size_t s = 1, q = s;
        while (q < t.size() && !isspace(uint8_t(t[q]))) ++q;
        h_.End(std::string_view(t).substr(s, q - s));
        return;
    }
    size_t end = t.size();
    bool self = false;
    while (end > 0 && isspace(uint8_t(t[end - 1]))) --end;
    if (end > 0 && t[end - 1] == '/') { self = true; --end; }
    size_t q = 0;
    while (q < end && !isspace(uint8_t(t[q])) && t[q] != '/') ++q;
    std::string_view name = std::string_view(t).substr(0, q);
    attrs_.clear();
    while (q < end) {
        while (q < end && isspace(uint8_t(t[q]))) ++q;
        size_t ns = q;
        while (q < end && t[q] != '=' && !isspace(uint8_t(t[q]))) ++q;
        std::string_view an = std::string_view(t).substr(ns, q - ns);
        while (q < end && isspace(uint8_t(t[q]))) ++q;
        if (q >= end || t[q] != '=') { if (an.empty()) break; continue; }
        ++q;
        while (q < end && isspace(uint8_t(t[q]))) ++q;
        if (q >= end) break;
        char qc = t[q];
        if (qc != '"' && qc != '\'') break;
        size_t vs = ++q;
        while (q < end && t[q] != qc) ++q;
        attrs_.push_back({an, std::string_view(t).substr(vs, q - vs)});
        ++q;
    }
    h_.Start(name, attrs_, self);
    if (self) h_.End(name);
}

std::string XmlDecode(std::string_view s) {
    if (s.find('&') == std::string_view::npos) return std::string(s);
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { r += s[i]; continue; }
        size_t semi = s.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10) { r += '&'; continue; }
        std::string_view ent = s.substr(i + 1, semi - i - 1);
        uint32_t cp = 0;
        if (ent == "amp") cp = '&';
        else if (ent == "lt") cp = '<';
        else if (ent == "gt") cp = '>';
        else if (ent == "quot") cp = '"';
        else if (ent == "apos") cp = '\'';
        else if (!ent.empty() && ent[0] == '#') {
            bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
            cp = uint32_t(strtoul(std::string(ent.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10));
        }
        if (!cp || cp > 0x10FFFF) { r += '&'; continue; }
        if (cp < 0x80) r += char(cp);
        else if (cp < 0x800) { r += char(0xC0 | (cp >> 6)); r += char(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { r += char(0xE0 | (cp >> 12)); r += char(0x80 | ((cp >> 6) & 63)); r += char(0x80 | (cp & 63)); }
        else { r += char(0xF0 | (cp >> 18)); r += char(0x80 | ((cp >> 12) & 63)); r += char(0x80 | ((cp >> 6) & 63)); r += char(0x80 | (cp & 63)); }
        i = semi;
    }
    return r;
}

std::string_view XmlAttrValue(const std::vector<XmlAttr>& a, std::string_view name) {
    for (auto& x : a) if (x.name == name) return x.value;
    return {};
}

// =============================================================== JSON
const Json* Json::Get(std::string_view key) const {
    if (type != JObj) return nullptr;
    for (auto& kv : obj) if (kv.first == key) return &kv.second;
    return nullptr;
}
const Json& Json::operator[](std::string_view key) const {
    static const Json null;
    const Json* j = Get(key);
    return j ? *j : null;
}
const Json& Json::At(size_t i) const {
    static const Json null;
    return type == JArr && i < arr.size() ? arr[i] : null;
}

namespace {
struct JsonParser {
    std::string_view s;
    size_t p = 0, maxDepth = 128;
    void Ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p; }
    bool Lit(const char* w) {
        size_t n = strlen(w);
        if (s.substr(p, n) != w) return false;
        p += n;
        return true;
    }
    static void Utf8(std::string& o, uint32_t cp) {
        if (cp < 0x80) o += char(cp);
        else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
        else { o += char(0xF0 | (cp >> 18)); o += char(0x80 | ((cp >> 12) & 63)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
    }
    bool Hex4(uint32_t& v) {
        if (p + 4 > s.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[p++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool String(std::string& o) {
        if (p >= s.size() || s[p] != '"') return false;
        ++p;
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') return true;
            if (c != '\\') { o += c; continue; }
            if (p >= s.size()) return false;
            char e = s[p++];
            switch (e) {
            case 'n': o += '\n'; break;
            case 't': o += '\t'; break;
            case 'r': o += '\r'; break;
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case 'u': {
                uint32_t cp;
                if (!Hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && p + 6 <= s.size() && s[p] == '\\' && s[p + 1] == 'u') {
                    p += 2;
                    uint32_t lo;
                    if (!Hex4(lo)) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                Utf8(o, cp);
                break;
            }
            default: o += e; break;
            }
        }
        return false;
    }
    bool Value(Json& j, size_t depth) {
        if (depth > maxDepth) return false;
        Ws();
        if (p >= s.size()) return false;
        char c = s[p];
        if (c == '{') {
            j.type = Json::JObj;
            ++p;
            Ws();
            if (p < s.size() && s[p] == '}') { ++p; return true; }
            for (;;) {
                Ws();
                std::string k;
                if (!String(k)) return false;
                Ws();
                if (p >= s.size() || s[p++] != ':') return false;
                j.obj.emplace_back(std::move(k), Json{});
                if (!Value(j.obj.back().second, depth + 1)) return false;
                Ws();
                if (p >= s.size()) return false;
                if (s[p] == ',') { ++p; continue; }
                if (s[p] == '}') { ++p; return true; }
                return false;
            }
        }
        if (c == '[') {
            j.type = Json::JArr;
            ++p;
            Ws();
            if (p < s.size() && s[p] == ']') { ++p; return true; }
            for (;;) {
                j.arr.emplace_back();
                if (!Value(j.arr.back(), depth + 1)) return false;
                Ws();
                if (p >= s.size()) return false;
                if (s[p] == ',') { ++p; continue; }
                if (s[p] == ']') { ++p; return true; }
                return false;
            }
        }
        if (c == '"') { j.type = Json::JStr; return String(j.s); }
        if (Lit("true")) { j.type = Json::JBool; j.b = true; return true; }
        if (Lit("false")) { j.type = Json::JBool; j.b = false; return true; }
        if (Lit("null")) { j.type = Json::JNull; return true; }
        size_t st = p;
        while (p < s.size() && (isdigit(uint8_t(s[p])) || strchr("+-.eE", s[p]))) ++p;
        if (st == p) return false;
        j.type = Json::JNum;
        j.n = strtod(std::string(s.substr(st, p - st)).c_str(), nullptr);
        return true;
    }
};
} // namespace

bool ParseJson(std::string_view text, Json& out, size_t maxDepth) {
    if (text.size() >= 3 && uint8_t(text[0]) == 0xEF && uint8_t(text[1]) == 0xBB && uint8_t(text[2]) == 0xBF) text.remove_prefix(3);
    JsonParser jp{text, 0, maxDepth};
    out = Json{};
    return jp.Value(out, 0);
}

// =============================================================== ZIP
namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t U64(const uint8_t* p) { return uint64_t(U32(p)) | (uint64_t(U32(p + 4)) << 32); }
} // namespace

ZipReader::~ZipReader() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
}

bool ZipReader::ReadAt(uint64_t off, void* buf, size_t n) {
    if (inMem_) {
        if (off + n > mem_.size()) return false;
        std::memcpy(buf, mem_.data() + off, n);
        return true;
    }
    return ReadFileRange(h_, off, buf, n);
}

bool ZipReader::OpenFile(const std::wstring& path, std::wstring* err) {
    h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, 0, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) { if (err) *err = L"cannot open the file"; return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h_, &sz);
    size_ = uint64_t(sz.QuadPart);
    return Parse(err);
}

bool ZipReader::OpenMemory(std::string data, std::wstring* err) {
    mem_ = std::move(data);
    inMem_ = true;
    size_ = mem_.size();
    return Parse(err);
}

bool ZipReader::Parse(std::wstring* err) {
    auto fail = [&](const wchar_t* w) { if (err) *err = w; return false; };
    if (size_ < 22) return fail(L"not a zip file");
    size_t tail = size_t(std::min<uint64_t>(size_, 65557));
    std::vector<uint8_t> t(tail);
    if (!ReadAt(size_ - tail, t.data(), tail)) return fail(L"read error");
    ptrdiff_t eocd = -1;
    for (ptrdiff_t i = ptrdiff_t(tail) - 22; i >= 0; --i)
        if (U32(&t[size_t(i)]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) return fail(L"not a zip file");
    const uint8_t* e = &t[size_t(eocd)];
    uint64_t count = U16(e + 10), cdSize = U32(e + 12), cdOff = U32(e + 16);
    if ((count == 0xFFFF || cdSize == 0xFFFFFFFF || cdOff == 0xFFFFFFFF) && eocd >= 20 && U32(&t[size_t(eocd) - 20]) == 0x07064b50) {
        uint64_t z64 = U64(&t[size_t(eocd) - 20 + 8]);
        uint8_t r[56];
        if (z64 + 56 <= size_ && ReadAt(z64, r, 56) && U32(r) == 0x06064b50) { count = U64(r + 32); cdSize = U64(r + 40); cdOff = U64(r + 48); }
    }
    // Some programs note the wrong place for the directory. It always lies right before this last record.
    const uint64_t last = size_ - tail + uint64_t(eocd);
    uint8_t sig[4];
    if (cdOff + cdSize != last && cdSize >= 4 && cdSize <= last && (cdOff + 4 > size_ || !ReadAt(cdOff, sig, 4) || U32(sig) != 0x02014b50) && ReadAt(last - cdSize, sig, 4) && U32(sig) == 0x02014b50) cdOff = last - cdSize;
    if (cdOff + cdSize > size_ || cdSize > (64u << 20)) return fail(L"bad zip directory");
    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (cdSize && !ReadAt(cdOff, cd.data(), cd.size())) return fail(L"read error");
    size_t p = 0;
    while (p + 46 <= cd.size() && entries_.size() < 100000) {
        const uint8_t* c = &cd[p];
        if (U32(c) != 0x02014b50) break;
        ZipEntry en;
        en.flags = U16(c + 8);
        en.method = U16(c + 10);
        en.csize = U32(c + 20);
        en.usize = U32(c + 24);
        size_t nl = U16(c + 28), xl = U16(c + 30), cl = U16(c + 32);
        en.offset = U32(c + 42);
        if (p + 46 + nl + xl + cl > cd.size()) break;
        const uint8_t* x = c + 46 + nl;
        for (size_t k = 0; k + 4 <= xl;) {
            uint16_t id = U16(x + k), sz = U16(x + k + 2);
            if (k + 4 + sz > xl) break;
            if (id == 1) {
                size_t q = 0;
                const uint8_t* d = x + k + 4;
                if (en.usize == 0xFFFFFFFF && q + 8 <= sz) { en.usize = U64(d + q); q += 8; }
                if (en.csize == 0xFFFFFFFF && q + 8 <= sz) { en.csize = U64(d + q); q += 8; }
                if (en.offset == 0xFFFFFFFF && q + 8 <= sz) { en.offset = U64(d + q); q += 8; }
            }
            k += 4 + size_t(sz);
        }
        en.name.assign(reinterpret_cast<const char*>(c + 46), nl);
        for (auto& ch : en.name) if (ch == '\\') ch = '/';
        entries_.push_back(std::move(en));
        p += 46 + nl + xl + cl;
    }
    if (entries_.empty() && count) return fail(L"unreadable zip directory");
    return true;
}

const ZipEntry* ZipReader::Find(std::string_view name) const {
    for (auto& e : entries_)
        if (e.name.size() == name.size() && _strnicmp(e.name.data(), name.data(), name.size()) == 0) return &e;
    return nullptr;
}

bool ZipReader::Read(const ZipEntry& e, std::string& out, size_t maxOut) {
    out.clear();
    if ((e.flags & 1) || (e.method != 0 && e.method != 8)) return false;
    if (e.usize > maxOut || e.csize > maxOut + (1u << 20)) return false;
    uint8_t lh[30];
    if (!ReadAt(e.offset, lh, 30) || U32(lh) != 0x04034b50) return false;
    uint64_t data = e.offset + 30 + U16(lh + 26) + U16(lh + 28);
    if (data > size_ || e.csize > size_ - data) return false;
    if (e.method == 0) {
        if (e.csize != e.usize) return false;
        out.resize(size_t(e.csize));
        return !e.csize || ReadAt(data, out.data(), out.size());
    }
    std::vector<uint8_t> src(size_t(e.csize));
    if (e.csize && !ReadAt(data, src.data(), src.size())) return false;
    out.reserve(size_t(e.usize));
    return InflateRaw(src.data(), src.size(), out, maxOut);
}

} // namespace glimpse::proj
