#include "fil_comic.h"
#include "fil_common.h"
#include "fil_doc.h"
#include "fil_epub.h"
#include <algorithm>
#include <shlwapi.h>

namespace glimpse::fil::comic {
namespace {

constexpr size_t kKept = 96u << 20, kFactBytes = 2u << 20;

std::vector<std::wstring> Parts(const std::wstring& n) {
    std::vector<std::wstring> v(1);
    for (const wchar_t c : n) if (c == L'/' || c == L'\\') v.emplace_back(); else v.back() += c;
    return v;
}
bool IsFacts(const std::wstring& name) {
    const size_t p = name.find_last_of(L"/\\");
    return _wcsicmp(name.c_str() + (p == std::wstring::npos ? 0 : p + 1), L"ComicInfo.xml") == 0;
}

} // namespace

std::wstring g_listed;
unsigned g_listedIn = 0;

bool IsBook(const std::wstring& path) { return path.size() > 5 && _wcsicmp(path.c_str() + path.size() - 5, L".epub") == 0; }
bool IsComic(const std::wstring& ext) { return ExtIn(ext, {L"cbz", L"cbr", L"cb7", L"cbt"}); }

bool IsPage(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || !ExtIn(ToLower(name.substr(dot + 1)), {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"webp", L"gif", L"bmp", L"tif", L"tiff", L"avif", L"heic", L"heif", L"jxl"})) return false;
    for (auto& p : Parts(name)) if (p[0] == L'.' ? p != L"." && p != L".." : p == L"__MACOSX") return false;   // hidden, or what macOS adds
    return true;
}

bool Before(const std::wstring& a, const std::wstring& b) {
    const auto x = Parts(a), y = Parts(b);
    for (size_t i = 0; i < x.size() && i < y.size(); ++i) {
        const bool fx = i + 1 == x.size(), fy = i + 1 == y.size();
        if (fx != fy) return fx;
        if (const int c = StrCmpLogicalW(x[i].c_str(), y[i].c_str())) return c < 0;
    }
    return a < b;
}

bool PicSize(const std::string& s, UINT& w, UINT& h) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    w = h = 0;
    if (n > 24 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)) { w = Be32(p + 16); h = Be32(p + 20); }
    else if (n > 10 && !memcmp(p, "GIF8", 4)) { w = Le16(p + 6); h = Le16(p + 8); }
    else if (n > 26 && p[0] == 'B' && p[1] == 'M' && Le32(p + 14) >= 40) { w = Le32(p + 18); h = UINT(std::abs(int(Le32(p + 22)))); }
    else if (n > 30 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "WEBP", 4)) {
        if (!memcmp(p + 12, "VP8X", 4)) { w = (Le32(p + 24) & 0xFFFFFF) + 1; h = (Le32(p + 26) >> 8) + 1; }
        else if (!memcmp(p + 12, "VP8L", 4)) { const uint32_t v = Le32(p + 21); w = (v & 0x3FFF) + 1; h = (v >> 14 & 0x3FFF) + 1; }
        else if (!memcmp(p + 12, "VP8 ", 4)) { w = Le16(p + 26) & 0x3FFF; h = Le16(p + 28) & 0x3FFF; }
    } else if (n > 4 && p[0] == 0xFF && p[1] == 0xD8) {
        for (size_t at = 2; at + 9 < n;) {
            if (p[at] != 0xFF) { ++at; continue; }
            const uint8_t m = p[at + 1];
            if (m == 0xFF) { ++at; continue; }
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) { h = UINT(p[at + 5] << 8 | p[at + 6]); w = UINT(p[at + 7] << 8 | p[at + 8]); break; }
            if (m == 0xDA || m == 0xD9) break;
            at += m == 1 || (m >= 0xD0 && m <= 0xD8) ? 2 : 2 + size_t(p[at + 2] << 8 | p[at + 3]);
        }
    }
    if (!w || !h || w > 200000 || h > 200000) { w = h = 0; return false; }
    return true;
}

std::shared_ptr<Book> Book::Open(const std::wstring& path, const Stop& stop, std::wstring& err, bool* locked) {
    auto b = std::make_shared<Book>();
    b->path_ = path;
    size_t shut = 0;
    std::string facts;
    auto zip = std::make_unique<zip::Archive>();
    if (IsBook(path)) {   // an e-book: only if it is nothing but pictures, in the order the book gives
        opc::Package z(stop);
        epub::Book e;
        if (!z.z.Open(path, 100000, &err, 32u << 20) || !epub::Open(z, e, err, false)) return nullptr;
        for (auto& part : epub::Pictures(z, e)) if (const auto* f = z.z.Find(part.c_str())) b->pages.push_back({part, 0, 0, false, size_t(f - z.z.Entries().data())});
        if (b->pages.size() > kMostPages) b->pages.resize(kMostPages);
        if (b->pages.empty() || !zip->Open(path, 100000, &err, 32u << 20)) { err = L"a book to read"; return nullptr; }
        b->zip_ = std::move(zip);
        b->kind = L"EPUB";
        b->title = e.title;
        b->rightToLeft = e.rightToLeft;
        b->info = std::move(e.info);
        for (size_t i = 0; i < b->pages.size(); ++i) b->byEntry_[b->pages[i].entry] = int(i);
        return b;
    }
    // By what is inside: many .cbr files are ZIP archives, and the other way round.
    if (zip->Open(path, 100000, nullptr, 32u << 20) && !zip->Entries().empty()) {
        const auto& all = zip->Entries();
        bool plain = true;
        for (size_t i = 0; i < all.size(); ++i) {
            const auto& e = all[i];
            if (e.isDir || e.isLink || !IsPage(e.name)) continue;
            if (e.flags & 1) { ++shut; continue; }
            plain = plain && (e.method == 0 || e.method == 8);
            b->pages.push_back({e.name, 0, 0, false, i});
        }
        for (auto& e : all) if (IsFacts(e.name) && !(e.flags & 1)) { zip->Extract(e, facts, kFactBytes); break; }
        if (plain) { b->zip_ = std::move(zip); b->kind = L"ZIP"; }
        else b->pages.clear();   // packed in a way only the archive library knows
    }
    if (!b->zip_) {
        shut = 0;
        b->walk_ = std::make_unique<libarc::Walk>();
        if (!b->walk_->Open(path, err)) return nullptr;
        libarc::Item it;
        size_t i = 0;
        int step = 0;
        for (; i < 100000 && !stop() && (step = b->walk_->Next(it)) > 0; ++i) {
            if (it.file && IsPage(it.path)) b->pages.push_back({it.path, 0, 0, false, i});
            else if (it.file && facts.empty() && IsFacts(it.path) && !b->walk_->Read(facts, kFactBytes, stop)) facts.clear();
        }
        if (step < 0 && b->pages.empty()) { err = b->walk_->Error(); return nullptr; }
        b->at_ = SIZE_MAX;
        uint8_t h[8] = {};
        File f(path);
        f.Read(0, h, 8);
        b->kind = !memcmp(h, "Rar!", 4) ? L"RAR" : !memcmp(h, "7z\xBC\xAF", 4) ? L"7-Zip" : !memcmp(h, "PK", 2) ? L"ZIP" : L"tar";
    }
    if (stop()) { err = L"cancelled"; return nullptr; }
    if (b->pages.empty()) {
        if (locked) *locked = shut > 0;
        err = shut ? L"protected with a password" : L"no pages in it";
        return nullptr;
    }
    std::stable_sort(b->pages.begin(), b->pages.end(), [](const Page& x, const Page& y) { return Before(x.name, y.name); });
    if (b->pages.size() > kMostPages) b->pages.resize(kMostPages);
    for (size_t i = 0; i < b->pages.size(); ++i) b->byEntry_[b->pages[i].entry] = int(i);
    if (!facts.empty()) b->Facts(facts);
    return b;
}

bool Book::Read(int page, std::string& out, const Stop& stop, size_t max) {
    std::lock_guard one(lock_);
    out.clear();
    if (page < 0 || size_t(page) >= pages.size() || stop()) return false;
    const size_t want = pages[size_t(page)].entry;
    bool cut = false;
    if (zip_) {
        const auto& e = zip_->Entries()[want];
        return zip_->Extract(e, out, max, &cut) && !out.empty() && (!cut || max < kPageBytes);
    }
    if (const auto k = kept_.find(page); k != kept_.end()) { out = k->second.substr(0, max); return !out.empty(); }
    std::wstring err;
    if (at_ > want) {
        walk_ = std::make_unique<libarc::Walk>();
        at_ = 0;
        if (!walk_->Open(path_, err)) { at_ = SIZE_MAX; return false; }
    }
    libarc::Item it;
    for (;;) {
        if (stop() || walk_->Next(it) <= 0) { at_ = SIZE_MAX; return false; }
        const size_t now = at_++;
        const auto p = byEntry_.find(now);
        const bool mine = now == want;
        // On the way, only pages close to the wanted one are worth keeping.
        if (!mine && (p == byEntry_.end() || std::abs(p->second - page) > 8 || kept_.count(p->second) || it.size > kKept / 4)) continue;
        std::string data;
        const bool ok = walk_->Read(data, kPageBytes, stop) && !data.empty();
        if (ok && data.size() <= kKept / 4) {
            keptBytes_ += data.size();
            kept_[p->second] = data;
            while (keptBytes_ > kKept) {   // the farthest one goes
                auto away = kept_.begin();
                if (std::abs(kept_.rbegin()->first - page) > std::abs(away->first - page)) away = std::prev(kept_.end());
                keptBytes_ -= away->second.size();
                kept_.erase(away);
            }
        }
        if (mine) { if (ok) { out = std::move(data); if (out.size() > max) out.resize(max); } return ok; }
    }
}

void Book::Facts(const std::string& xml) {
    doc::Xml x(xml);
    doc::Tag t;
    std::string_view text;
    std::string tag, value;
    std::map<std::string, std::wstring> f;
    for (int k; (k = x.Next(t, text)) != 0;) {
        if (k == 1) {
            if (t.close) { if (tag == t.qname && !value.empty()) { std::wstring w = Utf8ToWide(value.c_str(), value.size()); if (w.size() > 2000) w.resize(2000); f.emplace(tag, w); } tag.clear(); }
            else if (t.qname == "Page") {
                const std::string at = doc::Attr(t.attrs, "Image"), wide = doc::Attr(t.attrs, "DoublePage");
                const size_t i = size_t(strtoul(at.c_str(), nullptr, 10));
                if (!at.empty() && i < pages.size() && (wide == "true" || wide == "True" || wide == "1")) pages[i].wide = true;
            } else if (!t.self) tag = t.qname;
            value.clear();
        } else if (!tag.empty() && value.size() < 8000) { if (k == 2) doc::AppendText(value, text); else value.append(text); }
    }
    auto trim = [](std::wstring s) { while (!s.empty() && iswspace(s.back())) s.pop_back(); size_t i = 0; while (i < s.size() && iswspace(s[i])) ++i; return s.substr(i); };
    for (auto& [k, v] : f) v = trim(v);
    rightToLeft = f["Manga"] == L"YesAndRightToLeft";
    title = f["Series"];
    if (!f["Number"].empty()) title += (title.empty() ? L"#" : L" #") + f["Number"];
    if (!f["Title"].empty()) title += (title.empty() ? L"" : L": ") + f["Title"];
    InfoSection s;
    s.title = L"Comic";
    auto row = [&](const wchar_t* name, const std::wstring& v) { if (!v.empty()) s.rows.push_back({name, v}); };
    row(L"Title", f["Title"]);
    row(L"Series", f["Series"]);
    row(L"Number", f["Number"].empty() || f["Count"].empty() || f["Count"] == L"-1" ? f["Number"] : f["Number"] + L" of " + f["Count"]);
    row(L"Volume", f["Volume"] == L"-1" ? L"" : f["Volume"]);
    std::wstring date = f["Year"] == L"-1" ? L"" : f["Year"];
    for (const char* k : {"Month", "Day"}) if (const int n = _wtoi(f[k].c_str()); !date.empty() && n > 0 && n < 32) date += Format(L"-%02d", n); else break;
    row(L"Date", date);
    for (auto [k, name] : {std::pair{"Writer", L"Writer"}, {"Penciller", L"Pencils"}, {"Inker", L"Inks"}, {"Colorist", L"Colours"}, {"Letterer", L"Lettering"}, {"CoverArtist", L"Cover"}, {"Editor", L"Editor"}, {"Translator", L"Translation"},
                           {"Publisher", L"Publisher"}, {"Imprint", L"Imprint"}, {"Genre", L"Genre"}, {"LanguageISO", L"Language"}, {"AgeRating", L"Age rating"}, {"Summary", L"Summary"}, {"Notes", L"Notes"}}) row(name, f[k]);
    if (rightToLeft) row(L"Reading", L"Right to left");
    if (!s.rows.empty()) info.push_back(std::move(s));
}

bool Cover(IWICImagingFactory* wic, const std::wstring& path, int px, const Stop& stop, thumbs::Pixels& out) {
    const double t0 = NowMs();
    const Stop enough = [&] { return NowMs() - t0 > 8000 || (stop && stop()); };
    std::wstring err;
    const auto b = Book::Open(path, enough, err);
    std::string data;
    for (int i = 0; b && i < 3 && size_t(i) < b->pages.size(); ++i)   // two more, for damaged ones
        if (b->Read(i, data, enough) && Decode(wic, reinterpret_cast<const uint8_t*>(data.data()), data.size(), px, out, nullptr, nullptr, kPageBytes)) return true;
    return false;
}

} // namespace glimpse::fil::comic
