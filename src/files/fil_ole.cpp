// Pluto "files" module - see fil_ole.h.
#include "fil_ole.h"
#include <objbase.h>
#include <propidl.h>
#pragma comment(lib, "ole32.lib")

namespace glimpse::fil::ole {

ComPtr<IStorage> Open(const std::wstring& path) {
    ComPtr<IStorage> root;
    if (FAILED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root))) root.Reset();
    return root;
}

bool Stream(IStorage* root, const wchar_t* name, std::string& out, size_t cap) {
    out.clear();
    ComPtr<IStream> s;
    STATSTG st{};
    if (!root || FAILED(root->OpenStream(name, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &s)) || FAILED(s->Stat(&st, STATFLAG_NONAME))) return false;
    // Grown as it is read: a damaged file may say that it is enormous.
    const uint64_t size = std::min<uint64_t>(st.cbSize.QuadPart, cap);
    for (size_t at = 0; at < size;) {
        const ULONG want = ULONG(std::min<uint64_t>(size - at, 4u << 20));
        ULONG got = 0;
        out.resize(at + want);
        const HRESULT hr = s->Read(out.data() + at, want, &got);
        out.resize(at += got);
        if (FAILED(hr) || !got) break;
    }
    return !out.empty();
}

std::vector<InfoSection> Info(IStorage* root) {
    std::vector<InfoSection> out;
    ComPtr<IPropertySetStorage> sets;
    if (!root || FAILED(root->QueryInterface(IID_PPV_ARGS(&sets)))) return out;
    InfoSection s{L"Document", {}};
    const auto read = [&](const FMTID& set, std::initializer_list<std::pair<PROPID, const wchar_t*>> list) {
        ComPtr<IPropertyStorage> ps;
        if (FAILED(sets->Open(set, STGM_READ | STGM_SHARE_EXCLUSIVE, &ps))) return;
        UINT cp = CP_ACP;
        const auto get = [&](PROPID id, PROPVARIANT& v) { PROPSPEC q{PRSPEC_PROPID}; q.propid = id; PropVariantInit(&v); return ps->ReadMultiple(1, &q, &v) == S_OK; };
        PROPVARIANT v;
        if (get(PID_CODEPAGE, v) && v.vt == VT_I2) cp = UINT(uint16_t(v.iVal));
        PropVariantClear(&v);
        for (auto& [id, name] : list) {
            if (!get(id, v)) { PropVariantClear(&v); continue; }
            std::wstring t;
            if (v.vt == VT_LPSTR && v.pszVal) {
                const int n = int(strnlen(v.pszVal, 4000));
                t.resize(size_t(n));
                t.resize(size_t(std::max(0, MultiByteToWideChar(cp == 1200 ? CP_ACP : cp, 0, v.pszVal, n, t.data(), n))));
            }
            else if (v.vt == VT_LPWSTR && v.pwszVal) t.assign(v.pwszVal, wcsnlen(v.pwszVal, 4000));
            else if (v.vt == VT_I4 && v.lVal > 0) t = Group(uint64_t(v.lVal));
            else if (v.vt == VT_FILETIME && (v.filetime.dwHighDateTime || v.filetime.dwLowDateTime)) t = id == PIDSI_EDITTIME ? L"" : ShortDate(v.filetime);
            PropVariantClear(&v);
            for (auto& c : t) if (c < L' ') c = L' ';
            while (!t.empty() && t.back() == L' ') t.pop_back();
            if (!t.empty()) s.rows.push_back({name, t});
        }
    };
    read(FMTID_SummaryInformation, {{PIDSI_TITLE, L"Title"}, {PIDSI_SUBJECT, L"Subject"}, {PIDSI_AUTHOR, L"Author"}, {PIDSI_LASTAUTHOR, L"Last saved by"}, {PIDSI_KEYWORDS, L"Keywords"}, {PIDSI_COMMENTS, L"Comments"},
                                    {PIDSI_CREATE_DTM, L"Created"}, {PIDSI_LASTSAVE_DTM, L"Last saved"}, {PIDSI_LASTPRINTED, L"Last printed"}, {PIDSI_PAGECOUNT, L"Pages"}, {PIDSI_WORDCOUNT, L"Words"}, {PIDSI_APPNAME, L"Made with"}});
    read(FMTID_DocSummaryInformation, {{15, L"Company"}, {14, L"Manager"}, {2, L"Category"}});   // company, manager, category
    if (!s.rows.empty()) out.push_back(std::move(s));
    return out;
}

bool Next(const View& v, size_t& at, Record& r) {
    if (at + 8 > v.n) return false;
    const uint16_t head = v.U16(at);
    r.ver = uint8_t(head & 15);
    r.inst = uint16_t(head >> 4);
    r.type = v.U16(at + 2);
    r.at = at;
    r.data = v.Part(at + 8, v.U32(at + 4));
    at += 8 + r.data.n;
    r.next = at;
    return true;
}

bool Find(const View& v, uint16_t type, Record& r, int inst) {
    for (size_t at = 0; Next(v, at, r);) if (r.type == type && (inst < 0 || r.inst == inst)) return true;
    return false;
}

bool Blip(const View& v, page::Picture& p) {
    Record r;
    size_t at = 0;
    if (!Next(v, at, r) || r.type < 0xF01A || r.type > 0xF02A) return false;
    size_t head = 16u << (r.inst & 1);   // one or two checksums
    auto out = std::make_shared<std::string>();
    if (r.type <= 0xF01C) {              // EMF, WMF, Mac PICT: drawings, mostly compressed
        if (r.type == 0xF01C) return false;
        const uint32_t size = r.data.U32(head + 28);
        const bool packed = r.data.U8(head + 32) != 0xFE;
        const View d = r.data.Part(head + 34, size ? size : size_t(-1));
        if (d.n < 8) return false;
        if (packed) { if (!zip::Inflate(d.p + 2, d.n - 2, *out, 32u << 20)) return false; }   // behind zlib's two bytes
        else out->assign(reinterpret_cast<const char*>(d.p), d.n);
    } else {
        const View d = r.data.Part(head + 1);
        if (d.n < 16 || d.n > (64u << 20)) return false;
        if (r.type == 0xF01F && d.U16(0) != 0x4D42) {   // a bitmap without its file header
            const uint32_t info = d.U32(0), bits = d.U16(14), comp = d.U32(16), used = d.U32(32);
            if (info < 40 || info > 124 || used > 256) return false;
            const uint32_t start = 14 + info + (bits <= 8 ? (used ? used : 1u << bits) * 4 : used * 4) + (info == 40 && comp == 3 ? 12 : 0), all = uint32_t(14 + d.n);
            out->assign("BM");
            for (uint32_t x : {all, 0u, start}) out->append(reinterpret_cast<const char*>(&x), 4);
        }
        out->append(reinterpret_cast<const char*>(d.p), d.n);
    }
    p.data = std::move(out);
    return true;
}

void Props::Read(const Record& r) {
    const size_t n = std::min<size_t>(r.inst, r.data.n / 6);
    size_t more = n * 6;
    for (size_t i = 0; i < n; ++i) {
        const uint16_t id = r.data.U16(i * 6);
        Value v{r.data.U32(i * 6 + 2), {}};
        if (id & 0x8000) { v.more = r.data.Part(more, v.v); more += v.more.n; }
        all[id & 0x3FFF] = v;
    }
}

std::vector<page::Picture> Pictures(const View& group, const View& rest) {
    std::vector<page::Picture> out;
    Record store, r;
    if (!Find(group, 0xF001, store)) return out;
    size_t all = 0;   // unpacked; a small file can ask for a lot
    for (size_t at = 0; out.size() < 4000 && Next(store.data, at, r);) {
        page::Picture p;
        if (all > (384u << 20)) break;
        if (r.type == 0xF007) {
            const size_t name = r.data.U8(33);
            if (!Blip(r.data.Part(36 + name), p) && r.data.U32(20)) Blip(rest.Part(r.data.U32(28)), p);
        } else Blip(store.data.Part(r.at), p);
        if (p.data) all += p.data->size();
        out.push_back(std::move(p));   // also an unreadable one: they are numbered
    }
    return out;
}

} // namespace glimpse::fil::ole
