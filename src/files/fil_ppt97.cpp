// Pluto "files" module - old presentations (ppt, pps): the slides of PowerPoint 97 to 2003 with text, pictures and shapes at their places.
// Written from Microsoft's published description of the format. Macros aren't looked at, nothing is played or fetched, and a damaged part
// is left out.
#include "fil_ole.h"
#include "fil_slides.h"
#include <set>

namespace glimpse::fil::slides {
namespace {

using ole::View;
using ole::Record;
using ole::Props;
using page::Look;

enum Type : uint16_t {
    kDocument = 0x03E8, kDocumentAtom = 0x03E9, kSlide = 0x03EE, kSlideAtom = 0x03EF, kNotes = 0x03F0, kEnvironment = 0x03F2, kSlidePersist = 0x03F3, kMaster = 0x03F8, kShowInfo = 0x03F9, kExternals = 0x0409, kDrawingGroup = 0x040B,
    kDrawing = 0x040C, kFonts = 0x07D5, kScheme = 0x07F0, kPlaceholder = 0x0BC3, kOutlineRef = 0x0F9E, kTextHeader = 0x0F9F, kTextChars = 0x0FA0, kStyleText = 0x0FA1, kMasterStyle = 0x0FA3, kTextBytes = 0x0FA8, kFont = 0x0FB7, kString = 0x0FBA,
    kLinkId = 0x0FD3, kLink = 0x0FD7, kNumberAt = 0x0FD8, kHeadersFooters = 0x0FD9, kHeadersFootersAtom = 0x0FDA, kLinkRange = 0x0FDF, kSlideList = 0x0FF0, kInteractive = 0x0FF2, kInteractiveAtom = 0x0FF3, kUserEdit = 0x0FF5, kCurrentUser = 0x0FF6,
    kDateAt = 0x0FF7, kAnyDateAt = 0x0FF8, kFooterAt = 0x0FFA, kPersist = 0x1772,
    kGroup = 0xF003, kShape = 0xF004, kShapeAtom = 0xF00A, kOptions = 0xF00B, kGroupBox = 0xF009, kTextbox = 0xF00D, kChildAnchor = 0xF00F, kAnchor = 0xF010, kClient = 0xF011,
};

struct Level {   // how a paragraph of one level looks
    bool bullet = false, ownFont = false, ownColor = false, ownSize = false;
    wchar_t sign = 0x2022;
    int font = -1, signFont = -1, signSize = 100, line = 100, before = 0, after = 0, left = 0, indent = 0, size = 18, script = 0;
    uint32_t color = 0x01000000, signColor = 0x01000000;   // the last byte: a place in the scheme, or FE for a colour itself
    uint8_t align = 0;
    bool bold = false, italic = false, under = false;
};
using Levels = std::array<Level, 5>;

size_t ReadPara(const View& v, size_t at, uint32_t mask, Level* l) {
    const auto u16 = [&] { const uint16_t x = v.U16(at); at += 2; return x; };
    if (mask & 0xF) { const uint16_t f = u16(); if (l) { if (mask & 1) l->bullet = f & 1; if (mask & 2) l->ownFont = f & 2; if (mask & 4) l->ownColor = f & 4; if (mask & 8) l->ownSize = f & 8; } }
    if (mask & 0x80) { const auto x = u16(); if (l && x) l->sign = wchar_t(x); }
    if (mask & 0x10) { const auto x = u16(); if (l) l->signFont = x; }
    if (mask & 0x40) { const auto x = int16_t(u16()); if (l) l->signSize = x; }
    if (mask & 0x20) { if (l) l->signColor = v.U32(at); at += 4; }
    if (mask & 0x800) { const auto x = u16(); if (l) l->align = x == 1 ? 1 : x == 2 ? 2 : x == 3 ? 3 : 0; }
    if (mask & 0x1000) { const auto x = int16_t(u16()); if (l) l->line = x; }
    if (mask & 0x2000) { const auto x = int16_t(u16()); if (l) l->before = x; }
    if (mask & 0x4000) { const auto x = int16_t(u16()); if (l) l->after = x; }
    if (mask & 0x100) { const auto x = int16_t(u16()); if (l) l->left = x; }
    if (mask & 0x400) { const auto x = int16_t(u16()); if (l) l->indent = x; }
    if (mask & 0x8000) at += 2;
    if (mask & 0x100000) at += 2 + size_t(v.U16(at)) * 4;
    if (mask & 0x10000) at += 2;
    if (mask & 0xE0000) at += 2;
    if (mask & 0x200000) at += 2;
    return at;
}
size_t ReadChars(const View& v, size_t at, uint32_t mask, Level* l) {
    const auto u16 = [&] { const uint16_t x = v.U16(at); at += 2; return x; };
    if (mask & 0xFFFF) { const uint16_t f = u16(); if (l) { if (mask & 1) l->bold = f & 1; if (mask & 2) l->italic = f & 2; if (mask & 4) l->under = f & 4; } }
    if (mask & 0x10000) { const auto x = u16(); if (l) l->font = x; }
    if (mask & 0x200000) at += 2;
    if (mask & 0x400000) at += 2;
    if (mask & 0x800000) at += 2;
    if (mask & 0x20000) { const auto x = u16(); if (l && x >= 1 && x <= 4000) l->size = x; }
    if (mask & 0x40000) { if (l) l->color = v.U32(at); at += 4; }
    if (mask & 0x80000) { const auto x = int16_t(u16()); if (l) l->script = x; }
    return at;
}

struct Words {   // a text as the file keeps it: letters, and beside them how they look
    int type = 4;
    std::wstring text;
    View look;
    std::vector<std::pair<uint32_t, uint32_t>> marks;   // place, what goes there: the number of the slide, its date, its footer
    struct Range { uint32_t from, to, link; };
    std::vector<Range> links;
};

struct Place { float kx = 1, ky = 1, ox = 0, oy = 0; };   // from the space inside a group to the slide

class Ppt97 final : public Reader {
public:
    explicit Ppt97(const page::Stop& stop) : stop_(stop) {}

    bool Open(const std::wstring& path, Deck& d, std::wstring& err) override {
        auto root = ole::Open(path);
        if (!root) { err = L"not a presentation"; return false; }
        ComPtr<IStorage> newer;   // saved for 95 and 97 at once
        if (SUCCEEDED(root->OpenStorage(L"PP97_DUALSTORAGE", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &newer))) d.info = ole::Info(root.Get()); else newer = root;
        if (!ole::Stream(newer.Get(), L"PowerPoint Document", all_)) { err = L"not a presentation of PowerPoint 97 or newer"; return false; }
        std::string user;
        ole::Stream(newer.Get(), L"Current User", user, 1 << 20);
        file_ = View(all_);
        const View u(user);
        if (u.U32(12) == 0xF3D1C4DF) { err = doc::kLocked; return false; }
        if (!Places(u.U32(16), err)) return false;
        if (stop_()) return false;
        Record r;
        View doc;
        if (Record x; At(docId_, x) && x.type == kDocument) doc = x.data;
        else for (size_t at = 0; ole::Next(file_, at, r);) if (r.type == kDocument) doc = r.data;   // the last one
        if (!doc) { err = L"not a presentation of PowerPoint 97 or newer"; return false; }
        if (ole::Find(doc, kDocumentAtom, r)) {
            d.w = std::clamp(float(r.data.I32(0)) / 6, 48.f, 6000.f);
            d.h = std::clamp(float(r.data.I32(4)) / 6, 48.f, 6000.f);
            first_ = r.data.U16(32);
        }
        w_ = d.w; h_ = d.h;
        for (size_t at = 0; ole::Next(doc, at, r);) {
            if (r.type == kSlideList) List(r);
            else if (r.type == kEnvironment) Environment(r.data);
            else if (r.type == kExternals) Links(r.data);
            else if (r.type == kHeadersFooters && r.inst == 3) footers_ = r.data;
            else if (r.type == kDrawingGroup) {
                std::string art;
                ole::Stream(newer.Get(), L"Pictures", art);
                Record g;
                size_t k = 0;
                if (ole::Next(r.data, k, g)) { blips_ = ole::Pictures(g.data, View(art)); if (Record o; ole::Find(g.data, kOptions, o)) usual_.Read(o); }
                numbers_.assign(blips_.size(), -1);
            }
        }
        if (slides_.empty()) for (size_t at = 0; ole::Next(file_, at, r);) if (r.type == kSlide && r.data.n) { Entry e; e.at = r.at; e.found = true; slides_.push_back(e); }   // the list is lost
        if (slides_.empty()) { err = L"no slides"; return false; }
        d.count = slides_.size();
        d.status = L"PowerPoint 97-2003 presentation";
        if (d.info.empty()) d.info = ole::Info(root.Get());
        return true;
    }

    std::unique_ptr<Slide> Next() override {
        auto s = std::make_unique<Slide>();
        const size_t i = next_++;
        if (i >= slides_.size()) return s;
        const Entry& e = slides_[i];
        Record r, x;
        if (e.found) { size_t at = e.at; if (!ole::Next(file_, at, r)) return s; }
        else if (!At(e.ref, r)) return s;
        if (r.type != kSlide) return s;
        out_ = s.get();
        letters_ = 0;
        entry_ = &e;
        number_ = int(i) + first_;
        const View slide = r.data;
        View atom;
        if (ole::Find(slide, kSlideAtom, x)) atom = x.data;
        if (ole::Find(slide, kShowInfo, x)) s->hidden = x.data.U16(10) & 4;
        const uint16_t flags = atom ? atom.U16(20) : 7;
        // A slide's master may be a master of titles, which has the main one behind it.
        std::vector<View> behind;
        for (uint32_t id = atom.U32(12); id && behind.size() < 3;) {
            const auto m = masters_.find(id);
            if (m == masters_.end() || !At(m->second, x)) break;
            behind.push_back(x.data);
            if (x.type != kSlide) break;
            Record a;
            id = ole::Find(x.data, kSlideAtom, a) ? a.data.U32(12) : 0;
        }
        Scheme(slide, flags & 2 ? behind : std::vector<View>{});
        Styles(behind);
        View foot;
        if (ole::Find(slide, kHeadersFooters, x)) foot = x.data; else foot = footers_;
        Foot(foot);
        base_.clear();
        for (size_t k = behind.size(); k-- > 0;) if (const View a = Art(behind[k])) Remember(a, 0);
        Paper(slide, flags & 4 ? behind : std::vector<View>{});
        if (!behind.empty() && flags & 1) { under_ = true; Drawing(behind[0]); under_ = false; }
        Drawing(slide);
        if (s->title.empty() && !e.texts.empty()) for (auto& t : e.texts) if (t.type == 0 || t.type == 6) { s->title = t.text; break; }
        if (s->title.empty()) for (auto& q : s->shapes) { for (auto& b : q.text) if (!b.text.empty()) { s->title = b.text; break; } if (!s->title.empty()) break; }
        for (auto& c : s->title) if (c < L' ') c = L' ';
        if (const auto n = notes_.find(atom.U32(16)); n != notes_.end() && At(n->second, x)) NotesOf(x.data, s->notes);
        out_ = nullptr;
        entry_ = nullptr;
        return s;
    }

private:
    struct Entry { uint32_t ref = 0; size_t at = 0; bool found = false; std::vector<Words> texts; };

    // ---------------------------------------------------------------- where the parts are: every save adds to the file and to this list
    bool Places(uint32_t at, std::wstring& err) {
        std::set<uint32_t> seen;
        for (size_t p = at; seen.insert(uint32_t(p)).second && seen.size() < 2000;) {
            Record r, t;
            size_t q = p;
            if (!ole::Next(file_, q, r) || r.type != kUserEdit) break;
            if (r.data.n >= 32 && r.data.U32(28)) { err = doc::kLocked; return false; }
            if (seen.size() == 1) docId_ = r.data.U32(16);
            q = r.data.U32(12);
            if (ole::Next(file_, q, t) && t.type == kPersist) for (size_t k = 0; k + 4 <= t.data.n;) {
                const uint32_t head = t.data.U32(k);
                k += 4;
                for (uint32_t i = 0; i < head >> 20 && k + 4 <= t.data.n; ++i, k += 4) places_.emplace((head & 0xFFFFF) + i, t.data.U32(k));   // the newest is found first
            }
            if (!(p = r.data.U32(8))) break;
        }
        return true;
    }
    bool At(uint32_t id, Record& r) const {
        const auto i = places_.find(id);
        if (i == places_.end()) return false;
        size_t at = i->second;
        return ole::Next(file_, at, r);
    }
    void List(const Record& l) {
        Record r;
        Entry* e = nullptr;
        for (size_t at = 0; ole::Next(l.data, at, r);) {
            if (r.type == kSlidePersist) {
                const uint32_t ref = r.data.U32(0), id = r.data.U32(12);
                e = nullptr;
                if (l.inst == 1) masters_[id] = ref;
                else if (l.inst == 2) notes_[id] = ref;
                else if (l.inst == 0 && slides_.size() < 20000) { slides_.push_back({}); e = &slides_.back(); e->ref = ref; }
            } else if (e) Text(r, e->texts);
        }
    }
    static void Text(const Record& r, std::vector<Words>& to) {   // records of texts, one after the other
        if (r.type == kTextHeader) { to.push_back({}); to.back().type = int(r.data.U32(0) & 15); return; }
        if (to.empty()) return;
        Words& w = to.back();
        if (r.type == kTextChars) { w.text.clear(); for (size_t i = 0; i + 1 < r.data.n && i < 2000000; i += 2) w.text += wchar_t(r.data.U16(i)); }
        else if (r.type == kTextBytes) { w.text.clear(); for (size_t i = 0; i < std::min<size_t>(r.data.n, 1000000); ++i) w.text += wchar_t(r.data.U8(i)); }
        else if (r.type == kStyleText) w.look = r.data;
        else if (r.type == kNumberAt || r.type == kDateAt || r.type == kAnyDateAt || r.type == kFooterAt) { if (w.marks.size() < 1000) w.marks.push_back({r.data.U32(0), r.type}); }
        else if (r.type == kInteractive) { if (Record a; r.inst == 0 && w.links.size() < 1000 && ole::Find(r.data, kInteractiveAtom, a)) w.links.push_back({0, 0, a.data.U32(4)}); }
        else if (r.type == kLinkRange && r.inst == 0 && !w.links.empty()) { w.links.back().from = r.data.U32(0); w.links.back().to = r.data.U32(4); }
    }
    void Environment(const View& v) {
        Record r, f;
        for (size_t at = 0; ole::Next(v, at, r);) {
            if (r.type == kFonts) for (size_t k = 0; ole::Next(r.data, k, f);) {
                if (f.type != kFont) continue;
                std::wstring n;
                for (size_t i = 0; i < 64 && f.data.U16(i); i += 2) n += wchar_t(f.data.U16(i));
                fontNames_[f.inst] = n;
            }
            else if (r.type == kMasterStyle && r.inst == 4) other_ = r.data;
        }
    }
    void Links(const View& v) {
        Record r, x;
        for (size_t at = 0; ole::Next(v, at, r);) {
            if (r.type != kLink) continue;
            uint32_t id = 0;
            std::wstring to;
            for (size_t k = 0; ole::Next(r.data, k, x);) if (x.type == kLinkId) id = x.data.U32(0); else if (x.type == kString && x.inst == 1) { to.clear(); for (size_t i = 0; i + 1 < x.data.n && i < 4000; i += 2) to += wchar_t(x.data.U16(i)); }
            if (id && (to.starts_with(L"http") || to.starts_with(L"mailto:"))) targets_[id] = to;
        }
    }

    // ---------------------------------------------------------------- colours and the look of each level
    void Scheme(const View& slide, const std::vector<View>& behind) {
        static const uint32_t usual[8] = {0xFFFFFF, 0, 0x808080, 0, 0xBBE0E3, 0x333399, 0x009999, 0x99CC00};
        std::copy(usual, usual + 8, scheme_);
        Record r;
        const auto take = [&](const View& v) { if (!ole::Find(v, kScheme, r, 1) || r.data.n < 32) return false; for (int i = 0; i < 8; ++i) scheme_[i] = Rgb(r.data.U32(size_t(i) * 4)); return true; };
        bool done = false;
        for (size_t i = behind.size(); i-- > 0;) done = take(behind[i]) || done;   // the main one, then the one of titles
        if (!done) take(slide);
    }
    static uint32_t Rgb(uint32_t v) { return (v & 255) << 16 | (v & 0xFF00) | (v >> 16 & 255); }
    uint32_t OfText(uint32_t v) const { const uint32_t k = v >> 24; return k < 8 ? scheme_[k] : Rgb(v); }
    uint32_t OfShape(uint32_t v, uint32_t own) const {   // own: the shape's fill, which some colours are made from
        const uint32_t k = v >> 24;
        if (k & 8) return scheme_[v & 7];
        if (k & 0x10) {
            const uint32_t how = v >> 8 & 15, by = v >> 16 & 255;
            if ((v & 0xFF) < 0xF0) { const uint32_t s = GetSysColor(int(v & 31)); return Rgb(s); }
            uint32_t o = 0;
            for (int i = 0; i < 24; i += 8) { const uint32_t c = own >> i & 255; o |= (how == 1 ? c * by / 255 : how == 2 ? 255 - (255 - c) * by / 255 : c) << i; }
            return o;
        }
        return Rgb(v);
    }
    static void ReadStyle(const View& v, bool numbered, Levels& l) {
        const int n = std::min<int>(v.U16(0), 5);
        size_t at = 2;
        for (int i = 0; i < n && at < v.n; ++i) {
            if (numbered) at += 2;
            uint32_t mask = v.U32(at);
            at = ReadPara(v, at + 4, mask, &l[size_t(i)]);
            mask = v.U32(at);
            at = ReadChars(v, at + 4, mask, &l[size_t(i)]);
            for (size_t k = size_t(i) + 1; k < l.size(); ++k) l[k] = l[size_t(i)];   // the next one says what is different
        }
    }
    void Styles(const std::vector<View>& behind) {
        for (auto& s : styles_) s = Levels{};
        Record r;
        std::map<int, View> all;
        for (size_t i = behind.size(); i-- > 0;) for (size_t at = 0; ole::Next(behind[i], at, r);) if (r.type == kMasterStyle && r.inst < 9) all[r.inst] = r.data;
        if (other_ && !all.count(4)) all[4] = other_;
        for (int t : {4, 0, 1, 2, 3, 5, 6, 7, 8}) {
            if (t >= 5) styles_[t] = styles_[t == 6 ? 0 : 1];
            if (const auto i = all.find(t); i != all.end()) ReadStyle(i->second, t >= 5, styles_[t]);
        }
    }

    // ---------------------------------------------------------------- shapes
    static View Art(const View& slide) {
        Record d, g;
        size_t at = 0;
        return ole::Find(slide, kDrawing, d) && ole::Next(d.data, at, g) ? g.data : View{};
    }
    void Remember(const View& v, int deep) {   // the master's places, which shapes on slides take their look from
        Record r, x;
        for (size_t at = 0; deep < 20 && ole::Next(v, at, r);) {
            if (r.type == kShape) {
                uint32_t id = 0;
                Props p;
                for (size_t k = 0; ole::Next(r.data, k, x);) if (x.type == kShapeAtom) id = x.data.U32(0); else if (x.type == kOptions) p.Read(x);
                if (id) base_[id] = std::move(p);
            } else if (r.type == kGroup) Remember(r.data, deep + 1);
        }
    }
    Props Whole(const Props& own) const {   // with what it takes from elsewhere
        Props p = usual_;
        const auto over = [&](const Props& q) { for (auto& [k, v] : q.all) if ((k & 63) == 63 && p.all.count(k)) { const uint32_t set = v.v >> 16; auto& o = p.all[k]; o.v = (o.v & ~(set | set << 16)) | (v.v & (set | set << 16)); } else p.all[k] = v; };
        if (const auto m = base_.find(own.Get(769)); own.Get(769) && m != base_.end()) over(m->second);
        over(own);
        return p;
    }
    void Drawing(const View& slide) {
        const View art = Art(slide);
        Record r;
        for (size_t at = 0; ole::Next(art, at, r);) if (r.type == kGroup) Group(r.data, {}, 0);
    }
    static bool Box(const Record& r, float b[4]) {   // left, top, right, bottom
        const View& v = r.data;
        if (r.type == kAnchor) {
            if (v.n >= 16) { b[1] = float(v.I32(0)); b[0] = float(v.I32(4)); b[2] = float(v.I32(8)); b[3] = float(v.I32(12)); }
            else if (v.n >= 8) { b[1] = v.I16(0); b[0] = v.I16(2); b[2] = v.I16(4); b[3] = v.I16(6); }
            else return false;
            return true;
        }
        if (v.n < 16) return false;
        for (int i = 0; i < 4; ++i) b[i] = float(v.I32(size_t(i) * 4));
        return true;
    }
    void Group(const View& v, Place at, int deep) {
        if (deep > 30) return;
        Record r, x;
        bool first = true;
        for (size_t k = 0; ole::Next(v, k, r) && out_->shapes.size() < 20000 && !stop_(); first = false) {
            if (r.type == kGroup) { Group(r.data, at, deep + 1); continue; }
            if (r.type != kShape) continue;
            if (first) {   // the group itself: its place, and the space inside
                float in[4], out[4];
                bool a = false, b = false;
                for (size_t q = 0; ole::Next(r.data, q, x);) if (x.type == kGroupBox) a = Box(x, in); else if (x.type == kAnchor || x.type == kChildAnchor) b = Box(x, out);
                if (deep && a && b && in[2] != in[0] && in[3] != in[1]) {
                    const float kx = (out[2] - out[0]) / (in[2] - in[0]), ky = (out[3] - out[1]) / (in[3] - in[1]);
                    at = {at.kx * kx, at.ky * ky, at.ox + at.kx * (out[0] - in[0] * kx), at.oy + at.ky * (out[1] - in[1] * ky)};
                }
                continue;
            }
            One(r.data, at);
        }
    }
    static const char* Name(int kind) {
        switch (kind) {
        case 2: return "roundRect"; case 3: return "ellipse"; case 4: return "diamond"; case 5: return "triangle"; case 6: return "rtTriangle"; case 7: return "parallelogram"; case 8: return "trapezoid"; case 9: return "hexagon"; case 10: return "octagon";
        case 11: return "plus"; case 12: return "star5"; case 13: return "rightArrow"; case 15: return "homePlate"; case 16: return "cube"; case 19: return "arc"; case 20: case 32: return "line"; case 21: return "plaque"; case 22: return "can"; case 23: return "donut";
        case 33: return "bentConnector2"; case 34: return "bentConnector3"; case 35: return "bentConnector4"; case 36: return "bentConnector5"; case 37: return "curvedConnector2"; case 38: return "curvedConnector3"; case 39: return "curvedConnector4"; case 40: return "curvedConnector5";
        case 53: return "ribbon"; case 54: return "ribbon2"; case 55: return "chevron"; case 56: return "pentagon"; case 57: return "noSmoking"; case 58: return "star8"; case 59: return "star16"; case 60: return "star32"; case 61: return "wedgeRectCallout"; case 62: return "wedgeRoundRectCallout";
        case 63: return "wedgeEllipseCallout"; case 64: return "wave"; case 65: return "foldedCorner"; case 66: return "leftArrow"; case 67: return "downArrow"; case 68: return "upArrow"; case 69: return "leftRightArrow"; case 70: return "upDownArrow"; case 71: return "irregularSeal1";
        case 72: return "irregularSeal2"; case 73: return "lightningBolt"; case 74: return "heart"; case 76: return "quadArrow"; case 77: return "leftArrowCallout"; case 78: return "rightArrowCallout"; case 79: return "upArrowCallout"; case 80: return "downArrowCallout"; case 84: return "bevel";
        case 85: return "leftBracket"; case 86: return "rightBracket"; case 87: return "leftBrace"; case 88: return "rightBrace"; case 91: return "bentArrow"; case 92: return "star24"; case 93: return "stripedRightArrow"; case 94: return "notchedRightArrow"; case 95: return "blockArc";
        case 96: return "smileyFace"; case 97: return "verticalScroll"; case 98: return "horizontalScroll"; case 99: return "circularArrow"; case 106: return "cloudCallout"; case 109: return "flowChartProcess"; case 110: return "flowChartDecision"; case 111: return "flowChartInputOutput";
        case 112: return "flowChartPredefinedProcess"; case 113: return "flowChartInternalStorage"; case 114: return "flowChartDocument"; case 115: return "flowChartMultidocument"; case 116: return "flowChartTerminator"; case 117: return "flowChartPreparation"; case 118: return "flowChartManualInput";
        case 119: return "flowChartManualOperation"; case 120: return "flowChartConnector"; case 121: return "flowChartPunchedCard"; case 122: return "flowChartPunchedTape"; case 123: return "flowChartSummingJunction"; case 124: return "flowChartOr"; case 125: return "flowChartCollate";
        case 126: return "flowChartSort"; case 127: return "flowChartExtract"; case 128: return "flowChartMerge"; case 130: return "flowChartOnlineStorage"; case 131: return "flowChartMagneticTape"; case 132: return "flowChartMagneticDisk"; case 133: return "flowChartMagneticDrum";
        case 134: return "flowChartDisplay"; case 135: return "flowChartDelay"; case 176: return "flowChartAlternateProcess"; case 177: return "flowChartOffpageConnector"; case 183: return "sun"; case 184: return "moon"; case 185: return "bracketPair"; case 186: return "bracePair"; case 187: return "star4";
        case 188: return "doubleWave";
        }
        return "rect";
    }
    static shape::Outline Own(const Props& p, float w, float h) {   // drawn by hand: points, and what to do with them
        shape::Outline o;
        o.text = D2D1::RectF(0, 0, w, h);
        const auto pts = p.all.find(325), seg = p.all.find(326);
        if (pts == p.all.end() || !pts->second.more) return o;
        const View v = pts->second.more, s = seg == p.all.end() ? View{} : seg->second.more;
        const size_t each = v.U16(4) == 0xFFF0 || v.U16(4) == 4 ? 4 : 8, n = std::min<size_t>(v.U16(0), (v.n - std::min<size_t>(v.n, 6)) / each);
        const float l = float(int32_t(p.Get(320))), t = float(int32_t(p.Get(321))), r = float(int32_t(p.Get(322, 21600))), b = float(int32_t(p.Get(323, 21600)));
        if (r == l || b == t) return o;
        const float kx = w / (r - l), ky = h / (b - t);
        const auto at = [&](size_t i, float* to) { const float x = each == 8 ? float(v.I32(6 + i * 8)) : v.I16(6 + i * 4), y = each == 8 ? float(v.I32(10 + i * 8)) : v.I16(8 + i * 4); to[0] = std::clamp((x - l) * kx, -20000.f, 20000.f); to[1] = std::clamp((y - t) * ky, -20000.f, 20000.f); };
        shape::Path q;
        size_t i = 0;
        const auto add = [&](char op, size_t points) { if (i + points > n) return false; shape::Cmd c{op, {}}; for (size_t k = 0; k < points; ++k) at(i++, c.v + k * 2); q.cmds.push_back(c); return true; };
        if (!s) { for (size_t k = 0; k < n; ++k) add(k ? 'L' : 'M', 1); }
        else for (size_t k = 0, m = std::min<size_t>(s.U16(0), s.n / 2); k < m && q.cmds.size() < 200000; ++k) {
            const uint16_t c = s.U16(6 + k * 2);
            const int kind = c >> 13, times = std::max(1, c & 0x1FFF);
            if (kind == 0) { for (int j = 0; j < times && add('L', 1); ++j) {} }
            else if (kind == 1) { for (int j = 0; j < times && add('C', 3); ++j) {} }
            else if (kind == 2) add('M', 1);
            else if (kind == 3) q.cmds.push_back({'Z', {}});
            else if (kind == 5) { const int what = c >> 8 & 31; if (what == 10) q.fill = '0'; else if (what == 11) q.stroke = false; }
            else if (kind == 4) { if (!q.cmds.empty()) o.paths.push_back(std::move(q)); q = {}; }
        }
        if (!q.cmds.empty()) o.paths.push_back(std::move(q));
        return o;
    }
    int PictureOf(uint32_t number, const Props* crop) {
        if (!number || number > blips_.size() || !blips_[number - 1].data) return -1;
        page::Picture p = blips_[number - 1];
        bool cut = false;
        if (crop) { const uint16_t side[4] = {258, 256, 259, 257}; for (int i = 0; i < 4; ++i) { p.crop[i] = std::clamp(float(int32_t(crop->Get(side[i]))) / 65536, 0.f, 0.95f); cut |= p.crop[i] > 0; } }
        if (cut) return Picture(p);
        int& known = numbers_[number - 1];
        return known >= 0 ? known : known = Picture(p);
    }
    void FillOf(const Props& p, Fill& f, bool paper = false) {
        if (p.Flag(447, 4) == 0 && !paper) return;
        const uint32_t color = OfShape(p.Get(385, paper ? 0x08000000 : 0xFFFFFF), 0xFFFFFF), back = OfShape(p.Get(387, 0xFFFFFF), color);
        const float a = std::clamp(float(p.Get(386, 65536)) / 65536, 0.f, 1.f), a2 = std::clamp(float(p.Get(388, 65536)) / 65536, 0.f, 1.f);
        const uint32_t kind = p.Get(384);
        f.kind = Fill::Solid;
        f.color = color;
        f.alpha = a;
        if (kind == 2 || kind == 3) { if (const int i = PictureOf(p.Get(390), nullptr); i >= 0) { f.kind = Fill::Picture; f.picture = i; f.tile = kind == 2 ? 1.f : 0.f; f.alpha = a; } }
        else if (kind >= 4 && kind <= 8) {
            f.kind = Fill::Gradient;
            f.radial = kind == 5 || kind == 6;
            const int focus = int32_t(p.Get(396));
            f.angle = 270 + float(int32_t(p.Get(395))) / 65536;
            std::vector<Fill::Stop> way{{0, color, a}, {1, back, a2}};
            if (const auto c = p.all.find(407); c != p.all.end() && c->second.more) {
                const View v = c->second.more;
                std::vector<Fill::Stop> s;
                for (size_t i = 0; i < v.U16(0) && i < 64 && 6 + i * 8 < v.n; ++i) s.push_back({std::clamp(float(v.U32(10 + i * 8)) / 65536, 0.f, 1.f), OfShape(v.U32(6 + i * 8), color), a});
                if (s.size() >= 2) way = std::move(s);
            }
            const float mid = std::clamp(std::abs(float(focus)) / 100, 0.f, 1.f);
            std::vector<Fill::Stop> back_(way.rbegin(), way.rend());
            for (auto& s : back_) s.at = 1 - s.at;
            if (f.radial || mid == 0) f.stops = way;
            else if (mid == 1) f.stops = back_;
            else {   // there and back again
                const auto& a1 = focus > 0 ? way : back_;
                const auto& b1 = focus > 0 ? back_ : way;
                for (auto s : a1) { s.at *= mid; f.stops.push_back(s); }
                for (auto s : b1) { s.at = mid + s.at * (1 - mid); f.stops.push_back(s); }
            }
            if (f.radial) { f.stops = back_; }
        }
    }
    void LineOf(const Props& p, uint32_t fill, Stroke& l) {
        if (p.Flag(511, 3) == 0) return;
        l.fill.kind = Fill::Solid;
        l.fill.color = OfShape(p.Get(448, 0), fill);
        l.fill.alpha = std::clamp(float(p.Get(449, 65536)) / 65536, 0.f, 1.f);
        l.width = std::clamp(float(p.Get(459, 9525)) / 9525, 0.25f, 200.f);
        const uint32_t dash = p.Get(462);
        l.dash = dash == 0 ? uint8_t(0) : dash == 2 || dash == 5 ? uint8_t(2) : dash == 3 || dash == 8 || dash == 10 ? uint8_t(3) : dash == 4 || dash == 9 ? uint8_t(4) : uint8_t(1);
        const auto end = [](uint32_t e) { return e == 0 ? uint8_t(0) : e == 3 || e == 4 ? uint8_t(2) : uint8_t(1); };
        l.head = end(p.Get(464));
        l.tail = end(p.Get(465));
    }
    void Paper(const View& slide, const std::vector<View>& behind) {   // the nearest one that says what is behind everything
        out_->back.kind = Fill::Solid;
        out_->back.color = scheme_[0];
        std::vector<View> all;
        if (behind.empty()) all.push_back(slide); else all = behind;
        for (auto& v : all) {
            const View art = Art(v);
            Record r, x;
            if (!ole::Find(art, kShape, r)) continue;
            Props p;
            for (size_t k = 0; ole::Next(r.data, k, x);) if (x.type == kOptions) p.Read(x);
            if (p.all.empty()) continue;
            Fill f;
            FillOf(p, f, true);
            if (f.kind != Fill::None) { out_->back = f; return; }
        }
    }
    void One(const View& v, const Place& at) {
        Record r;
        Props own;
        int kind = 0, holder = -1;
        uint32_t flags = 0;
        float b[4] = {};
        bool placed = false;
        View words;
        for (size_t k = 0; ole::Next(v, k, r);) {
            if (r.type == kShapeAtom) { kind = r.inst; flags = r.data.U32(4); }
            else if (r.type == kOptions) own.Read(r);
            else if (r.type == kAnchor || r.type == kChildAnchor) placed = Box(r, b);
            else if (r.type == kTextbox) words = r.data;
            else if (r.type == kClient) {
                if (Record x; ole::Find(r.data, kPlaceholder, x)) holder = x.data.U8(4);
            }
        }
        if (flags & (4 | 8 | 0x400) || !placed) return;   // the drawing itself, deleted, the paper
        const bool foot = holder == 7 || holder == 8 || holder == 9;
        if (under_ && holder > 0 && !(foot && Shown(holder))) return;
        const Props p = Whole(own);
        if (p.Flag(959, 1) == 1) return;   // hidden
        Shape s;
        float x0 = at.ox + at.kx * std::min(b[0], b[2]), x1 = at.ox + at.kx * std::max(b[0], b[2]), y0 = at.oy + at.ky * std::min(b[1], b[3]), y1 = at.oy + at.ky * std::max(b[1], b[3]);
        s.turn = float(int32_t(p.Get(4))) / 65536;
        if (const float t = std::fmod(std::fabs(s.turn), 180.f); t >= 45 && t < 135) {   // the box counts as if it lay on its side
            const float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, w = x1 - x0, h = y1 - y0;
            x0 = cx - h / 2; x1 = cx + h / 2; y0 = cy - w / 2; y1 = cy + w / 2;
        }
        s.r = D2D1::RectF(x0 / 6, y0 / 6, x1 / 6, y1 / 6);
        s.flipH = flags & 0x40;
        s.flipV = flags & 0x80;
        const float w = s.r.right - s.r.left, h = s.r.bottom - s.r.top;
        if (!(w >= 0 && h >= 0 && w < 100000 && h < 100000)) return;
        shape::Adjust adjust;
        if (kind == 2 && p.all.count(327)) adjust.push_back({"adj", double(int32_t(p.Get(327))) / 21600 * 100000});
        s.outline = kind == 0 || kind == 100 ? Own(p, w, h) : shape::Outline{};
        const bool line = kind == 20 || (kind >= 32 && kind <= 40);
        if (s.outline.paths.empty()) s.outline = shape::Preset(Name(kind), adjust, w * 9525.0, h * 9525.0);
        const int picture = PictureOf(p.Get(260), &p);
        if (picture >= 0) { s.fill.kind = Fill::Picture; s.fill.picture = picture; }
        else if (!line) FillOf(p, s.fill);
        const uint32_t color = s.fill.kind == Fill::Solid ? s.fill.color : scheme_[4];
        if (picture < 0 || own.Flag(511, 3) == 1) LineOf(p, color, s.line);
        const auto inset = [&](uint16_t id, float missing) { return p.all.count(id) ? std::clamp(float(int32_t(p.Get(id))) / 9525, 0.f, 500.f) : missing; };
        s.inset[0] = inset(129, 9.6f); s.inset[1] = inset(130, 4.8f); s.inset[2] = inset(131, 9.6f); s.inset[3] = inset(132, 4.8f);
        const uint32_t anchor = p.Get(135);
        s.anchor = anchor == 1 || anchor == 4 ? 1 : anchor == 2 || anchor == 5 ? 2 : 0;
        s.wrap = p.Get(133) != 2;
        if (const uint32_t flow = p.Get(136); flow == 1 || flow == 3 || flow == 5) s.textTurn = 90; else if (flow == 2) s.textTurn = 270;
        if (words) {
            std::vector<Words> all;
            Record x;
            for (size_t k = 0; ole::Next(words, k, x);) {
                if (x.type == kOutlineRef && entry_ && !under_ && x.data.U32(0) < entry_->texts.size() && all.size() < 100 && letters_ < 2000000) all.push_back(entry_->texts[x.data.U32(0)]);
                else Text(x, all);
            }
            for (auto& t : all) Paragraphs(t, s.text);
            if (anchor >= 3) for (auto& t : s.text) t.align = 1;
            if (!under_) for (auto& t : all) if ((t.type == 0 || t.type == 6) && out_->title.empty()) { out_->title = t.text; for (auto& q : s.text) q.kind = Block::Title; }
        }
        if (s.fill.kind == Fill::None && s.line.fill.kind == Fill::None && std::all_of(s.text.begin(), s.text.end(), [](auto& q) { return q.text.empty(); })) return;
        out_->shapes.push_back(std::move(s));
    }

    // ---------------------------------------------------------------- text
    void Foot(const View& v) {
        shown_ = 0;
        footer_ = date_ = L"";
        Record r;
        for (size_t at = 0; ole::Next(v, at, r);) {
            if (r.type == kHeadersFootersAtom) shown_ = r.data.U16(2);
            else if (r.type == kString) { std::wstring s; for (size_t i = 0; i + 1 < r.data.n && i < 2000; i += 2) s += wchar_t(r.data.U16(i)); if (r.inst == 0) date_ = s; else if (r.inst == 2) footer_ = s; }
        }
    }
    bool Shown(int holder) const { return holder == 7 ? (shown_ & 1) != 0 : holder == 8 ? (shown_ & 8) != 0 : (shown_ & 32) != 0; }
    static std::wstring Today() { wchar_t s[80]{}; GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, nullptr, nullptr, s, 80, nullptr); return s; }   // as PowerPoint fills it in
    std::wstring FontName(int i) const { const auto f = fontNames_.find(i); return f == fontNames_.end() ? std::wstring() : f->second; }
    void Paragraphs(const Words& w, std::vector<Block>& to) {
        const std::wstring& text = w.text;
        const Levels& levels = styles_[std::clamp(w.type, 0, 8)];
        if (to.size() > 20000 || (letters_ += text.size() + 16) > 2000000) return;   // a text can be named by any number of shapes
        struct ParaRun { size_t end; int level; uint32_t mask; size_t at; };
        struct CharRun { size_t end; uint32_t mask; size_t at; };
        std::vector<ParaRun> paras;
        std::vector<CharRun> chars;
        const View& v = w.look;
        size_t at = 0, done = 0;
        while (at + 10 <= v.n && done <= text.size()) { const size_t n = v.U32(at); if (!n || n > text.size() + 1 - done) break; done += n; ParaRun p{done, std::min<int>(v.U16(at + 4), 4), v.U32(at + 6), at + 10}; at = ReadPara(v, p.at, p.mask, nullptr); paras.push_back(p); }
        done = 0;
        while (at + 8 <= v.n && done <= text.size()) { const size_t n = v.U32(at); if (!n || n > text.size() + 1 - done) break; done += n; CharRun c{done, v.U32(at + 4), at + 8}; at = ReadChars(v, c.at, c.mask, nullptr); chars.push_back(c); }
        size_t pr = 0, cr = 0;
        bool first = to.empty();
        for (size_t from = 0; from <= text.size();) {
            size_t end = text.find(L'\r', from);
            if (end == std::wstring::npos) { end = text.size(); if (from == end && from && to.size()) break; }
            while (pr < paras.size() && paras[pr].end <= from) ++pr;
            Level l = levels[pr < paras.size() ? size_t(paras[pr].level) : 0];
            if (pr < paras.size()) ReadPara(v, paras[pr].at, paras[pr].mask, &l);
            Block b;
            b.align = l.align;
            b.left = std::clamp(float(l.left) / 6, 0.f, 3000.f);
            b.first = std::clamp(float(l.indent - l.left) / 6, -3000.f, 3000.f);
            b.line = l.line > 0 ? std::clamp(float(l.line) / 100, 0.3f, 6.f) : l.line < 0 ? std::max(-600.f, float(l.line) / 6) : 1.f;
            for (size_t i = from; i < end;) {
                while (cr < chars.size() && chars[cr].end <= i) ++cr;
                size_t stop = cr < chars.size() ? std::min(end, chars[cr].end) : end;
                int link = -1;
                for (auto& k : w.links) if (k.to > k.from) { if (i >= k.from && i < k.to) { if (const auto t = targets_.find(k.link); t != targets_.end()) link = LinkTo(t->second); stop = std::min<size_t>(stop, k.to); } else if (i < k.from) stop = std::min<size_t>(stop, k.from); }
                const auto look = LookOf(l, v, cr < chars.size() ? &chars[cr] : nullptr);
                Look o = look.first;
                o.link = link;
                if (link >= 0) o.underline = true;
                std::wstring s;
                for (size_t k = i; k < stop; ++k) {
                    wchar_t c = text[k];
                    bool said = false;
                    for (auto& m : w.marks) if (m.first == k) { s += m.second == kNumberAt ? std::to_wstring(number_) : m.second == kFooterAt ? footer_ : m.second == kAnyDateAt && shown_ & 4 ? date_ : Today(); said = true; }
                    if (said) continue;
                    if (c == 0x0B) c = L'\n';
                    else if (c == 0xFFFC || (c < L' ' && c != L'\t')) c = L' ';
                    if (c >= 0xF000 && c <= 0xF0FF) c = page::SymbolChar(c, look.first.font);
                    s += c;
                }
                if (!s.empty()) { b.runs.push_back({uint32_t(b.text.size()), uint32_t(s.size()), o}); b.text += s; }
                i = std::max(stop, i + 1);
            }
            if (b.runs.empty()) { while (cr < chars.size() && chars[cr].end <= from) ++cr; b.runs.push_back({0, 0, LookOf(l, v, cr < chars.size() ? &chars[cr] : nullptr).first}); }
            const Look& lead = b.runs[0].look;
            const float dip = lead.size * 96 / 72;
            const auto gap = [&](int n) { return n >= 0 ? dip * 1.2f * std::min(n, 1000) / 100 : std::min(600.f, float(-n) / 6); };
            b.before = first ? 0 : gap(l.before);
            b.after = gap(l.after);
            first = false;
            if (l.bullet && !b.text.empty()) {
                const std::wstring font = FontName(l.ownFont ? l.signFont : l.font);
                b.label = std::wstring(1, page::SymbolChar(l.sign, font));
                b.labelLook = lead;
                b.labelLook.underline = b.labelLook.bold = b.labelLook.italic = false;
                b.labelLook.link = -1;
                b.labelLook.script = 0;
                b.labelLook.font.clear();
                if (l.ownSize && l.signSize >= 25 && l.signSize <= 400) b.labelLook.size *= float(l.signSize) / 100; else if (l.ownSize && l.signSize < 0) b.labelLook.size = std::min(400.f, float(-l.signSize));
                if (l.ownColor) b.labelLook.color = OfText(l.signColor);
            }
            to.push_back(std::move(b));
            from = end + 1;
        }
    }
    template <class C> std::pair<Look, Level> LookOf(const Level& l, const View& v, const C* run) const {
        Level c = l;
        if (run) ReadChars(v, run->at, run->mask, &c);
        Look o;
        o.size = float(c.size);
        o.bold = c.bold; o.italic = c.italic; o.underline = c.under;
        o.color = OfText(c.color);
        o.font = FontName(c.font);
        o.script = c.script > 0 ? int8_t(1) : c.script < 0 ? int8_t(-1) : int8_t(0);
        return {o, c};
    }
    int LinkTo(const std::wstring& to) { const auto i = known_.find(to); return i != known_.end() ? i->second : known_[to] = Link(to); }
    void NotesOf(const View& v, std::wstring& to) {
        const auto look = [&](auto&& self, const View& n, int deep) -> void {
            Record r;
            for (size_t at = 0; deep < 20 && ole::Next(n, at, r);) {
                if (r.type == kTextbox) { std::vector<Words> all; Record x; for (size_t k = 0; ole::Next(r.data, k, x);) Text(x, all); for (auto& t : all) if (t.type == 2 && !t.text.empty()) { if (!to.empty()) to += L'\n'; for (wchar_t c : t.text) to += c == L'\r' || c == 0x0B ? L'\n' : c < L' ' ? L' ' : c; } }
                else if (r.type == kGroup || r.type == kShape) self(self, r.data, deep + 1);
            }
        };
        look(look, Art(v), 0);
    }

    const page::Stop stop_;
    std::string all_;
    View file_, other_, footers_;
    std::map<uint32_t, uint32_t> places_, masters_, notes_;
    uint32_t docId_ = 0;
    std::vector<Entry> slides_;
    const Entry* entry_ = nullptr;
    std::map<int, std::wstring> fontNames_;
    std::map<uint32_t, std::wstring> targets_;
    std::map<std::wstring, int> known_;
    std::vector<page::Picture> blips_;
    std::vector<int> numbers_;
    Props usual_;
    std::map<uint32_t, Props> base_;
    uint32_t scheme_[8] = {};
    std::array<Levels, 9> styles_;
    std::wstring footer_, date_;
    uint16_t shown_ = 0;
    bool under_ = false;
    size_t letters_ = 0;   // on this slide
    size_t next_ = 0;
    int first_ = 1, number_ = 1;
    float w_ = 960, h_ = 720;
    Slide* out_ = nullptr;
};

} // namespace

std::unique_ptr<Reader> ReadPpt97(const page::Stop& stop) { return std::make_unique<Ppt97>(stop); }

} // namespace glimpse::fil::slides
