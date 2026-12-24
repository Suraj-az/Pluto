// After Effects .aep (RIFX: big-endian RIFF) and .aepx (the same chunks as XML). Both are turned into one small
// chunk tree holding only what the report needs, then interpreted once:
//   RIFX "Egg!" -> head (version bits) ... LIST Fold -> LIST Item* ; LIST ExEn -> Utf8 (expression engine)
//   LIST Item -> idta (u16 type: 1 folder, 4 composition, 7 footage), Utf8 (name), LIST Sfdr (folder contents),
//                cdta (composition: fps = u32@8 / u32@4, duration = u32@44 / u32@48, size = u16@140 x u16@142),
//                LIST Layr (one per layer), LIST Pin (footage: sspc (4cc type @22, size u32@30 x u32@34),
//                opti ("Soli" + name @26 for solids), LIST Als2 -> alas (JSON with "fullpath"))
// The layout was checked against AE 16 (2019), 18 (2021) and 26 (2026) projects with known comp settings.
// .aepx: elements are named after the chunks (<Fold>, <Item>, <cdta bdata="hex"/>, <string> = Utf8, <alas>json,
// or <fileReference fullpath="..."/> in older files).
#include "proj_doc.h"
#include "core/util.h"
#include <shlwapi.h>
#include <algorithm>
#include <cstring>
#include <functional>

namespace glimpse::proj {
namespace {

constexpr size_t kMaxData = 64 * 1024;
constexpr size_t kMaxNodes = 400000;
constexpr size_t kMaxTreeRows = 3000;

struct Node {
    char id[4] = {};
    bool list = false;
    std::string data;
    std::vector<Node> kids;
    int layers = 0;   // LIST Layr children (counted, never loaded)
    bool Is(const char* s) const { return std::memcmp(id, s, 4) == 0; }
    const Node* Kid(const char* s) const {
        for (auto& k : kids) if (k.Is(s)) return &k;
        return nullptr;
    }
};

bool KeepList(const char* id) {
    static const char* lists[] = {"Fold", "Item", "Sfdr", "Pin ", "Als2", "ExEn"};
    for (auto* l : lists) if (std::memcmp(id, l, 4) == 0) return true;
    return false;
}
bool KeepData(const char* id) {
    static const char* d[] = {"head", "idta", "Utf8", "cdta", "sspc", "opti", "alas", "fref"};
    for (auto* l : d) if (std::memcmp(id, l, 4) == 0) return true;
    return false;
}

uint32_t BE32(const std::string& d, size_t o) {
    if (o + 4 > d.size()) return 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(d.data()) + o;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint16_t BE16(const std::string& d, size_t o) {
    if (o + 2 > d.size()) return 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(d.data()) + o;
    return uint16_t((p[0] << 8) | p[1]);
}

// ---------------------------------------------------------------- RIFX reader
class Rifx {
public:
    Rifx(std::function<bool(uint64_t, void*, size_t)> read, uint64_t size, const Cancelled& c)
        : read_(std::move(read)), size_(size), cancelled_(c) {}
    size_t nodes = 0;
    bool partial = false;
    size_t kept = 0, scanned = 0;
    bool Parse(Node& root, std::wstring& err) {
        uint8_t h[12];
        if (size_ < 12 || !read_(0, h, 12) || std::memcmp(h, "RIFX", 4) != 0) { err = L"not an After Effects project"; return false; }
        uint64_t declared = 8 + ((uint64_t(h[4]) << 24) | (h[5] << 16) | (h[6] << 8) | h[7]);
        partial = declared > size_;
        uint64_t end = std::min(size_, declared);
        std::memcpy(root.id, "RIFX", 4);
        root.list = true;
        return Walk(root, 12, end, 0);
    }
private:
    bool Walk(Node& parent, uint64_t off, uint64_t end, int depth) {
        if (depth > 64) { partial = true; return true; }
        while (off + 8 <= end) {
            if (nodes >= kMaxNodes || kept >= (64u << 20) || ++scanned > 2000000) { partial = true; return true; }
            if (cancelled_ && cancelled_()) return false;
            uint8_t h[12];
            if (!read_(off, h, 8)) { partial = true; return true; }
            uint64_t sz = (uint64_t(h[4]) << 24) | (h[5] << 16) | (h[6] << 8) | h[7];
            uint64_t body = off + 8;
            if (body + sz > end) { partial = true; sz = end - body; }   // truncated file: take what is there
            if (std::memcmp(h, "LIST", 4) == 0 && sz >= 4) {
                char lt[4];
                if (!read_(body, lt, 4)) { partial = true; return true; }
                if (std::memcmp(lt, "Layr", 4) == 0) parent.layers++;
                else if (KeepList(lt) && nodes < kMaxNodes) {
                    ++nodes;
                    Node n;
                    std::memcpy(n.id, lt, 4);
                    n.list = true;
                    if (!Walk(n, body + 4, body + sz, depth + 1)) return false;
                    parent.kids.push_back(std::move(n));
                }
            } else if (KeepData(reinterpret_cast<const char*>(h)) && nodes < kMaxNodes) {
                ++nodes;
                Node n;
                std::memcpy(n.id, h, 4);
                n.data.resize(size_t(std::min<uint64_t>(sz, kMaxData)));
                kept += n.data.size();
                if (sz > kMaxData) partial = true;
                if (!n.data.empty() && !read_(body, n.data.data(), n.data.size())) n.data.clear();
                parent.kids.push_back(std::move(n));
            }
            off = body + sz + (sz & 1);
        }
        return true;
    }
    std::function<bool(uint64_t, void*, size_t)> read_;
    uint64_t size_;
    const Cancelled& cancelled_;
};

// ---------------------------------------------------------------- AEPX reader
class AepxBuilder final : public XmlHandler {
public:
    Node root;
    bool sawRoot = false, partial = false;
    size_t skippedDepth = 0;
    size_t nodes = 0;
    AepxBuilder() { std::memcpy(root.id, "RIFX", 4); root.list = true; }

    void Start(std::string_view name, const std::vector<XmlAttr>& attrs, bool) override {
        if (stack_.size() >= 64 || skippedDepth) { ++skippedDepth; partial = true; return; }
        if (stack_.empty()) {
            sawRoot = name == "AfterEffectsProject";
            stack_.push_back(&root);
            return;
        }
        Node* parent = stack_.back();
        if (!parent || nodes >= kMaxNodes) { stack_.push_back(nullptr); return; }
        char id[4] = {' ', ' ', ' ', ' '};
        if (name == "string") std::memcpy(id, "Utf8", 4);
        else if (name == "fileReference") std::memcpy(id, "fref", 4);
        else if (name.size() <= 4) std::memcpy(id, name.data(), name.size());
        else { stack_.push_back(nullptr); return; }
        if (std::memcmp(id, "Layr", 4) == 0) { parent->layers++; stack_.push_back(nullptr); return; }
        bool list = KeepList(id), data = KeepData(id);
        if (!list && !data) { stack_.push_back(nullptr); return; }
        ++nodes;
        Node n;
        std::memcpy(n.id, id, 4);
        n.list = list;
        if (std::memcmp(id, "fref", 4) == 0) {
            n.data = XmlDecode(XmlAttrValue(attrs, "fullpath"));
        } else if (data) {
            std::string_view hex = XmlAttrValue(attrs, "bdata");
            if (hex.size() / 2 > kMaxData) partial = true;
            for (size_t i = 0; i + 1 < hex.size() && n.data.size() < kMaxData; i += 2) {
                auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0; };
                n.data += char((v(hex[i]) << 4) | v(hex[i + 1]));
            }
        }
        parent->kids.push_back(std::move(n));
        stack_.push_back(&parent->kids.back());
        text_ = data && !list;
        textBuf_.clear();
    }
    void End(std::string_view) override {
        if (skippedDepth) { --skippedDepth; return; }
        if (stack_.empty()) return;
        Node* n = stack_.back();
        if (n && text_ && (n->Is("Utf8") || n->Is("alas"))) n->data = XmlDecode(textBuf_);
        text_ = false;
        stack_.pop_back();
    }
    void Text(const char* p, size_t n) override {
        if (skippedDepth) return;
        if (text_ && n > kMaxData - textBuf_.size()) partial = true;
        if (text_ && textBuf_.size() < kMaxData) textBuf_.append(p, std::min(n, kMaxData - textBuf_.size()));
    }
private:
    // Pointers into parent->kids stay valid: a node's kids only grow while it is the innermost open element.
    std::vector<Node*> stack_;
    bool text_ = false;
    std::string textBuf_;
};

// ---------------------------------------------------------------- interpretation
struct AeVer { int major = 0, minor = 0, patch = 0, build = 0; };
AeVer DecodeHead(const std::string& d) {
    AeVer v;
    if (d.size() < 8) return v;
    uint32_t b = BE32(d, 4);
    auto bits = [&](int from, int n) { return int((b >> (32 - from - n)) & ((1u << n) - 1)); };
    v.major = bits(1, 5) * 8 + bits(10, 3);
    v.minor = bits(13, 4);
    v.patch = bits(17, 4);
    v.build = bits(24, 8);
    return v;
}

std::wstring TypeName(const std::string& fourcc, const std::wstring& path) {
    std::string t = fourcc;
    while (!t.empty() && (t.back() == ' ' || t.back() == 0)) t.pop_back();
    while (!t.empty() && (t[0] == ' ' || t[0] == 0)) t.erase(0, 1);
    if (t == "Soli") return L"Solid";
    std::wstring ext;
    size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos && path.find_last_of(L"\\/") < dot) ext = path.substr(dot + 1);
    for (auto& c : ext) c = towupper(c);
    if (!ext.empty()) return ext;
    if (t == "ZPEG") return L"JPEG";
    if (t == "png!") return L"PNG";
    if (t == "MooV") return L"QuickTime";
    return W(t);
}

struct Ctx {
    Doc& doc;
    bool embedded;
    std::wstring prefix;
    Section comps, footage, tree;
    uint64_t nComps = 0, nFootage = 0, nFolders = 0, nSolids = 0, nLayers = 0;
    std::vector<InfoRow> compInfo;
};

// Footage that is not at its saved path: After Effects also stores how many levels the project and the file sit below
// their common folder, so a moved or copied project finds its files again. Same rule here. Only local drives and the
// project's own drive or share are looked at.
std::wstring Relink(const std::wstring& project, const std::wstring& full, int up, int down) {
    if (full.empty() || project.empty()) return full;
    auto tryIt = [root = RootOf(project)](const std::wstring& p) {
        return (OnLocalDrive(p) || (!root.empty() && p.rfind(root, 0) == 0)) && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    if (tryIt(full)) return full;
    std::wstring tail = BaseNameOf(full), head = full.substr(0, full.size() - tail.size());
    if (up > 0 && down > 0 && up < 40 && down < 40) {
        std::wstring base = project;
        for (int i = 0; i < up && !base.empty(); ++i) base = DirOf(base);
        std::wstring rest = full, rel;
        for (int i = 0; i < down && !rest.empty(); ++i) { rel = rel.empty() ? BaseNameOf(rest) : BaseNameOf(rest) + L"\\" + rel; rest = DirOf(rest); }
        if (!base.empty() && tryIt(base + L"\\" + rel)) return base + L"\\" + rel;
    }
    // Collected projects keep everything in "(Footage)" next to the project.
    std::wstring dir = DirOf(project);
    for (const wchar_t* sub : {L"\\", L"\\(Footage)\\", L"\\Footage\\"}) if (tryIt(dir + sub + tail)) return dir + sub + tail;
    return full;
}

void Walk(Ctx& c, const Node& container, int depth) {
    if (depth > 48) return;
    struct It { const Node* n; int type; std::wstring name; };
    std::vector<It> items;
    for (auto& k : container.kids) {
        if (!k.Is("Item")) continue;
        It it{&k, 0, {}};
        if (const Node* id = k.Kid("idta")) it.type = BE16(id->data, 0);
        if (const Node* u = k.Kid("Utf8")) it.name = W(u->data);
        items.push_back(std::move(it));
    }
    for (auto& it : items) {
        const Node& k = *it.n;
        Row r;
        r.indent = depth;
        if (it.type == 1) {   // folder
            ++c.nFolders;
            const Node* sf = k.Kid("Sfdr");
            size_t n = 0;
            if (sf) for (auto& x : sf->kids) n += x.Is("Item");
            r.icon = 0xE8B7;
            r.iconColor = 0xE8B84A;
            r.cells = {{it.name}, {n ? Plural(n, L"item", L"items") : L"empty folder", kDim}};
            if (c.tree.rows.size() < kMaxTreeRows) c.tree.rows.push_back(std::move(r)); else ++c.tree.hiddenRows;
            if (sf) Walk(c, *sf, depth + 1);
            continue;
        }
        if (it.type == 4) {   // composition
            ++c.nComps;
            const Node* cd = k.Kid("cdta");
            std::wstring size, fps, dur;
            double fv = 0;
            if (cd && cd->data.size() >= 144) {
                uint32_t fd = BE32(cd->data, 4), fn = BE32(cd->data, 8), dn = BE32(cd->data, 44), dd = BE32(cd->data, 48);
                uint16_t w = BE16(cd->data, 140), h = BE16(cd->data, 142);
                if (w && h) size = Format(L"%u × %u", w, h);
                if (fd) { fv = double(fn) / fd; fps = FpsText(fv); }
                if (dd) dur = DurationText(double(dn) / dd, fv);
            }
            c.nLayers += uint64_t(k.layers);
            r.icon = 0xE8B2;
            r.cells = {{it.name}, {size, kDim}, {Format(L"%d", k.layers), kDim}};
            Row cr;
            cr.icon = 0xE8B2;
            cr.cells = {{it.name}, {size, kDim}, {fps, kDim}, {dur, kMono}, {Group(uint64_t(k.layers)), kDim}};
            c.comps.rows.push_back(std::move(cr));
            if (c.compInfo.size() < 40) {
                std::wstring v = size;
                if (!fps.empty()) v += L"  ·  " + fps;
                if (!dur.empty()) v += L"  ·  " + dur;
                c.compInfo.push_back({it.name, v});
            }
            r.cells[1].text = L"Composition" + (size.empty() ? L"" : L"  ·  " + size);
            r.cells.resize(2);
            if (c.tree.rows.size() < kMaxTreeRows) c.tree.rows.push_back(std::move(r)); else ++c.tree.hiddenRows;
            continue;
        }
        // footage (7) and anything else with a Pin
        const Node* pin = k.Kid("Pin ");
        std::wstring path, type, size, name = it.name;
        bool solid = false;
        if (pin) {
            if (const Node* als = pin->Kid("Als2")) {
                if (const Node* a = als->Kid("alas")) {
                    Json j;
                    if (ParseJson(a->data, j)) path = Relink(c.doc.filePath, W(j["fullpath"].Str()), int(j["ascendcount_base"].Number()), int(j["ascendcount_target"].Number()));
                }
                if (path.empty()) if (const Node* f = als->Kid("fref")) path = W(f->data);   // .aepx <fileReference fullpath="..."/>
            }
            if (path.empty()) if (const Node* f = pin->Kid("fref")) path = W(f->data);
            if (path.empty()) if (const Node* f = k.Kid("fref")) path = W(f->data);
            const Node* sp = pin->Kid("sspc");
            const Node* op = pin->Kid("opti");
            std::string four = sp && sp->data.size() >= 26 ? sp->data.substr(22, 4) : std::string();
            if (op && op->data.size() >= 4 && op->data.compare(0, 4, "Soli") == 0) {
                solid = true;
                four = "Soli";
                if (name.empty() && op->data.size() > 26) {
                    std::string sn = op->data.substr(26, 256);
                    sn.resize(strnlen(sn.c_str(), sn.size()));
                    name = W(sn);
                }
            }
            if (sp && sp->data.size() >= 38) {
                uint32_t w = BE32(sp->data, 30), h = BE32(sp->data, 34);
                if (w && h && w < 100000 && h < 100000) size = Format(L"%u × %u", w, h);
            }
            type = TypeName(four, path);
        }
        if (name.empty()) name = path.empty() ? L"(footage)" : BaseNameOf(path);
        if (solid) ++c.nSolids; else ++c.nFootage;
        std::wstring kind = type + (size.empty() ? L"" : L"  ·  " + size);
        r.icon = solid ? 0xE91F : 0xE8B9;
        r.cells = {{name}, {kind, kDim}};
        if (!path.empty()) {
            r.path = path;
            r.media = int(c.doc.media.size());
            MediaRef m;
            m.path = path;
            c.doc.media.push_back(std::move(m));
            Row fr;
            fr.icon = 0xE8B9;
            fr.media = r.media;
            fr.path = path;
            Cell pc{path, kDim};
            pc.link = true;
            fr.cells = {{name}, {kind, kDim}, pc};
            c.footage.rows.push_back(std::move(fr));
        }
        if (c.tree.rows.size() < kMaxTreeRows) c.tree.rows.push_back(std::move(r)); else ++c.tree.hiddenRows;
    }
}

bool Interpret(const Node& root, Doc& doc, bool embedded, const std::wstring& title, std::wstring& err) {
    const Node* fold = root.Kid("Fold");
    if (!fold) { err = L"no project items"; return false; }
    AeVer v;
    if (const Node* h = root.Kid("head")) v = DecodeHead(h->data);
    std::wstring year = AdobeYear(v.major, true);
    std::wstring app = L"After Effects" + (year.empty() ? std::wstring() : L" " + year);
    std::wstring ver = v.major ? Format(L"%d.%d", v.major, v.minor) + (v.patch ? Format(L".%d", v.patch) : L"") : L"";
    Ctx c{doc, embedded};
    c.comps.title = embedded ? L"Compositions in the template project" : L"Compositions";
    c.comps.cols = {{L"Name", 0}, {L"Frame size", 116}, {L"Frame rate", 92, true}, {L"Duration", 100, true}, {L"Layers", 64, true, true}};
    c.footage.title = embedded ? L"Footage in the template project" : L"Footage";
    c.footage.cols = {{L"Name", 230}, {L"Type", 150, false, true}, {L"Path", 0}};
    c.tree.title = embedded ? L"Template project panel" : L"Project panel";
    c.tree.cols = {{L"Name", 0}, {L"Kind", 240, false, true}};
    Walk(c, *fold, 0);
    auto byName = [](const Row& a, const Row& b) { return StrCmpLogicalW(a.cells[0].text.c_str(), b.cells[0].text.c_str()) < 0; };
    std::sort(c.comps.rows.begin(), c.comps.rows.end(), byName);
    std::sort(c.footage.rows.begin(), c.footage.rows.end(), byName);
    c.comps.badge = Group(c.nComps);
    c.footage.badge = Group(c.footage.rows.size());
    c.tree.badge = Plural(c.nComps + c.nFootage + c.nSolids, L"item", L"items") +
                   (c.nFolders ? L" in " + Plural(c.nFolders, L"folder", L"folders") : L"");

    std::wstring expr;
    if (const Node* ex = root.Kid("ExEn"))
        if (const Node* u = ex->Kid("Utf8")) expr = u->data.rfind("javascript", 0) == 0 ? L"JavaScript" : W(u->data) == L"extendscript" ? L"Legacy ExtendScript" : W(u->data);

    if (!embedded) {
        doc.badge = L"Ae";
        doc.title = title;
        doc.app = app;
        doc.subtitle = L"After Effects project" + (ver.empty() ? std::wstring() : L"  ·  saved with " + app + L" (" + ver + L")");
        doc.chips.push_back({Plural(c.nComps, L"composition", L"compositions")});
        doc.chips.push_back({Plural(c.nFootage, L"footage item", L"footage items")});
        if (c.nSolids) doc.chips.push_back({Plural(c.nSolids, L"solid", L"solids")});
        if (c.nFolders) doc.chips.push_back({Plural(c.nFolders, L"folder", L"folders")});
        if (c.nLayers) doc.chips.push_back({Plural(c.nLayers, L"layer", L"layers")});
        doc.countsStatus = Plural(c.nComps, L"composition", L"compositions") + L"  ·  " + Plural(c.nFootage, L"footage item", L"footage items");
    }
    if (!c.comps.rows.empty()) doc.sections.push_back(std::move(c.comps));
    if (!c.footage.rows.empty()) doc.sections.push_back(std::move(c.footage));
    if (!c.tree.rows.empty()) doc.sections.push_back(std::move(c.tree));
    Section pj;
    pj.title = embedded ? L"Template project" : L"Project";
    if (!ver.empty()) pj.kv.push_back({L"Saved with", app + L" (" + ver + (v.build ? Format(L" build %d", v.build) : L"") + L")"});
    if (!expr.empty()) pj.kv.push_back({L"Expressions", expr});
    pj.kv.push_back({L"Contents", Plural(c.nComps, L"composition", L"compositions") + L", " +
                                  Plural(c.nFootage, L"footage item", L"footage items") + L", " + Plural(c.nSolids, L"solid", L"solids")});
    doc.sections.push_back(std::move(pj));

    InfoSection is;
    is.title = embedded ? L"Template project" : L"Project";
    is.rows.push_back({L"Application", app + (ver.empty() ? L"" : L" (" + ver + L")")});
    is.rows.push_back({L"Compositions", Group(c.nComps)});
    is.rows.push_back({L"Footage", Group(c.nFootage)});
    is.rows.push_back({L"Solids", Group(c.nSolids)});
    is.rows.push_back({L"Folders", Group(c.nFolders)});
    is.rows.push_back({L"Layers", Group(c.nLayers)});
    if (!expr.empty()) is.rows.push_back({L"Expressions", expr});
    doc.info.push_back(std::move(is));
    if (!c.compInfo.empty()) {
        InfoSection ci;
        ci.title = L"Compositions";
        ci.rows = std::move(c.compInfo);
        doc.info.push_back(std::move(ci));
    }
    return true;
}

std::wstring TitleOf(const std::wstring& path) {
    std::wstring t = BaseNameOf(path);
    if (size_t dot = t.find_last_of(L'.'); dot != std::wstring::npos) t.resize(dot);
    return t;
}

} // namespace

bool ParseAepMemory(const std::string& data, Doc& doc, const Cancelled& cancelled, std::wstring& err, bool embedded) {
    Rifx r([&](uint64_t off, void* buf, size_t n) {
        if (off + n > data.size()) return false;
        std::memcpy(buf, data.data() + off, n);
        return true;
    }, data.size(), cancelled);
    Node root;
    if (!r.Parse(root, err)) return false;
    if (r.partial) doc.warning = L"Only part of the embedded project metadata was inspected.";
    return Interpret(root, doc, embedded, L"", err);
}

bool ParseAfterEffects(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err) {
    double t0 = NowMs();
    Node root;
    bool aepx = ToLower(path).size() > 5 && ToLower(path).rfind(L".aepx") == path.size() - 5;
    if (aepx) {
        AepxBuilder b;
        XmlPush xml(b);
        bool bad = false;
        Sink sink = [&](const char* p, size_t n) { if (!xml.Feed(p, n)) { bad = true; return false; } return true; };
        bool capped = false;
        if (!StreamGzipFile(path, sink, 1ull << 30, cancelled, err, nullptr, &capped)) return false;
        if (capped || b.partial || b.nodes >= kMaxNodes) doc.warning = L"Project metadata reached the inspection limit.";
        if (!b.sawRoot) { err = L"not an After Effects XML project"; return false; }
        if (bad) doc.warning = L"The project XML is damaged - this is what could be read.";
        root = std::move(b.root);
    } else {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { err = L"cannot open the file"; return false; }
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        Rifx r([h](uint64_t off, void* buf, size_t n) { return ReadFileRange(h, off, buf, n); }, uint64_t(sz.QuadPart), cancelled);
        bool ok = r.Parse(root, err);
        if (r.partial) doc.warning = L"Only part of the project metadata was inspected.";
        CloseHandle(h);
        if (!ok) return false;
    }
    if (cancelled && cancelled()) { err = L"cancelled"; return false; }
    doc.filePath = path;
    bool ok = Interpret(root, doc, false, TitleOf(path), err);
    Log(L"aep: parsed %s in %.0f ms", path.c_str(), NowMs() - t0);
    return ok;
}

} // namespace glimpse::proj
