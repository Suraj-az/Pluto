// Pluto "files" module - what the old Office files (Word and PowerPoint 97 to 2003) have in common: streams inside one file, OfficeArt
// records with their shapes and pictures, and the document's properties. Every read is checked against the end of the data.
#pragma once
#include "fil_page.h"
#include <objidl.h>
#include <cstring>
#include <map>

namespace glimpse::fil::ole {

struct View {
    const uint8_t* p = nullptr;
    size_t n = 0;
    View() = default;
    View(const uint8_t* d, size_t len) : p(d), n(len) {}
    View(const std::string& s) : p(reinterpret_cast<const uint8_t*>(s.data())), n(s.size()) {}
    explicit operator bool() const { return n > 0; }
    template <class T> T At(size_t o) const { T v{}; if (o <= n && sizeof v <= n - o) memcpy(&v, p + o, sizeof v); return v; }
    uint8_t U8(size_t o) const { return o < n ? p[o] : uint8_t(0); }
    uint16_t U16(size_t o) const { return At<uint16_t>(o); }
    int16_t I16(size_t o) const { return At<int16_t>(o); }
    uint32_t U32(size_t o) const { return At<uint32_t>(o); }
    int32_t I32(size_t o) const { return At<int32_t>(o); }
    View Part(size_t o, size_t len = size_t(-1)) const { return o >= n ? View{} : View{p + o, std::min(len, n - o)}; }
};

ComPtr<IStorage> Open(const std::wstring& path);
bool Stream(IStorage* root, const wchar_t* name, std::string& out, size_t cap = 512u << 20);
std::vector<InfoSection> Info(IStorage* root);   // title, author, dates, counts

// ---- OfficeArt: a record is 4 bits version, 12 bits instance, 16 bits type, 32 bits length, then its data
struct Record {
    uint16_t type = 0, inst = 0;
    uint8_t ver = 0;
    View data;
    size_t at = 0, next = 0;    // of the record itself and of what follows it, in the view it was read from
    bool Box() const { return ver == 15; }
};
bool Next(const View& v, size_t& at, Record& r);
bool Find(const View& v, uint16_t type, Record& r, int inst = -1);   // the first one, not looking into others
bool Blip(const View& v, page::Picture& p);                          // v starts at the record of a picture

struct Props {   // of a shape
    struct Value { uint32_t v = 0; View more; };
    std::map<uint16_t, Value> all;
    void Read(const Record& r);
    uint32_t Get(uint16_t id, uint32_t missing = 0) const { const auto i = all.find(id); return i == all.end() ? missing : i->second.v; }
    int Flag(uint16_t group, int bit) const {   // -1: not said
        const uint32_t v = Get(group);
        return v >> (16 + bit) & 1 ? int(v >> bit & 1) : -1;
    }
};
// The pictures of a file by number (from 1), as its drawing group lists them. rest: where those kept outside the list are.
std::vector<page::Picture> Pictures(const View& group, const View& rest);

} // namespace glimpse::fil::ole
