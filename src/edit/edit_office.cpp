// Pluto - Quick Edit: Office documents (edit.office) - Word (docx/docm/dotx/dotm), Excel (xlsx/xlsm/xltx),
// PowerPoint (pptx/pptm/ppsx/potx) and OpenDocument text (odt).
//
// Deliberately small and safe: Pluto doesn't lay documents out, so it edits only what it can change without
// touching formatting:
//   - Find & replace text everywhere (body, headers / footers, foot- / endnotes, slides + notes, shared strings
//     and inline cell text). Matches may span formatting runs: the replacement goes into the run where the
//     match starts, so it takes that run's formatting.
//   - Document properties (title, subject, author, keywords, category, comments) and "clear personal info".
//   - Save as plain text.
// Saving rewrites only the XML parts that changed; every other entry of the package is copied byte for byte
// (edit_zip.h), so images, styles, macros and signatures-to-be stay exactly as they were.
#include "edit/edit_doc.h"
#include "edit/edit_zip.h"
#include <shlwapi.h>
#include <shellapi.h>
#include "core/keymap.h"
#include <algorithm>
#include <map>
#include <xmllite.h>
#include <set>
#include <string_view>

namespace glimpse::edit {
namespace {
using doc::TextField;
using zipw::ToUtf8;
using zipw::FromUtf8;

enum class Kind { Word, Excel, Slides, Odt };

// ------------------------------------------------------------------ XML text helpers
std::wstring XmlDecode(const std::string& s) {
    std::wstring w = FromUtf8(s), o;
    o.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        if (w[i] != L'&') { o += w[i]; continue; }
        size_t e = w.find(L';', i);
        if (e == std::wstring::npos || e - i > 10) { o += w[i]; continue; }
        std::wstring ent = w.substr(i + 1, e - i - 1);
        if (ent == L"amp") o += L'&';
        else if (ent == L"lt") o += L'<';
        else if (ent == L"gt") o += L'>';
        else if (ent == L"quot") o += L'"';
        else if (ent == L"apos") o += L'\'';
        else if (!ent.empty() && ent[0] == L'#') {
            unsigned long cp = ent.size() > 1 && (ent[1] == L'x' || ent[1] == L'X') ? wcstoul(ent.c_str() + 2, nullptr, 16) : wcstoul(ent.c_str() + 1, nullptr, 10);
            if (cp >= 0x10000) { cp -= 0x10000; o += wchar_t(0xD800 + (cp >> 10)); o += wchar_t(0xDC00 + (cp & 0x3FF)); }
            else o += wchar_t(cp);
        } else { o += w.substr(i, e - i + 1); }
        i = e;
    }
    return o;
}
std::string XmlEncode(const std::wstring& w) {
    std::wstring o;
    for (wchar_t c : w) {
        switch (c) {
        case L'&': o += L"&amp;"; break;
        case L'<': o += L"&lt;"; break;
        case L'>': o += L"&gt;"; break;
        case L'"': o += L"&quot;"; break;
        default: o += c;
        }
    }
    return ToUtf8(o);
}

// XmlLite is a Windows component, delay-loaded only for Office Quick Edit.
using XmlVisitor = std::function<bool(IXmlReader*, std::wstring_view)>;
bool ValidXml(const std::string& bytes, const XmlVisitor& visit = {}) {
    static const auto createReader = [] {
        HMODULE module = LoadLibraryExW(L"xmllite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? reinterpret_cast<decltype(&CreateXmlReader)>(GetProcAddress(module, "CreateXmlReader")) : nullptr;
    }();
    if (!createReader) return false;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), UINT(bytes.size())));
    ComPtr<IXmlReader> xml;
    if (!stream || FAILED(createReader(IID_PPV_ARGS(&xml), nullptr)) || FAILED(xml->SetInput(stream.Get()))) return false;
    XmlNodeType type;
    HRESULT result;
    while ((result = xml->Read(&type)) == S_OK) {
        if (visit && type == XmlNodeType_Element) {
            const wchar_t* local = nullptr;
            if (xml->GetLocalName(&local, nullptr) != S_OK || !visit(xml.Get(), local)) return false;
        }
    }
    return result == S_FALSE;
}

enum class Section { All, Body, Header, Footer, Notes, Unknown };

struct TNode {
    Section section = Section::Body;
    uint32_t shape = 0;
    size_t start = 0, end = 0;    // content byte range in the part's XML
    size_t tagStart = 0;          // '<' of the opening tag (OOXML), for xml:space="preserve"
    bool ooxml = true, heading = false;
    std::wstring text, orig;
    int para = 0;
    bool locked = false;
};

struct CellLabel {
    std::wstring address;
    size_t begin = 0, end = 0, first = 0, limit = 0;
    size_t shared = SIZE_MAX, uses = 0;
    unsigned row = 0, column = 0;
    bool locked = false;
};

struct Part {
    std::wstring name;            // entry name
    std::string xml;
    std::vector<TNode> nodes;
    std::vector<CellLabel> labels;
    size_t tableStart = 0, tableEnd = 0;
    int paras = 0;
    size_t changes = 0, sharedOnly = 0;
    size_t rank = SIZE_MAX;
    std::wstring label;
};

#include "edit_office_outline.h"
#include "edit_office_package.h"

bool TagIs(const std::string& x, size_t i, const char* name) {   // x[i] == '<'
    size_t n = strlen(name);
    if (x.compare(i + 1, n, name) != 0) return false;
    char c = i + 1 + n < x.size() ? x[i + 1 + n] : '>';
    return c == '>' || c == ' ' || c == '/' || c == '\t' || c == '\r' || c == '\n';
}

#include "edit_office_document.h"

std::string Rebuild(const Part& p, const std::vector<TNode>& nodes, size_t first, size_t limit, size_t start, size_t end) {
    std::string out;
    out.reserve(end - start + 128);
    size_t at = start;
    for (size_t i = first; i < limit; ++i) {
        const auto& n = nodes[i];
        if (n.text == n.orig) continue;
        // keep spaces at the ends of a changed <w:t> / <a:t> run
        size_t contentStart = n.start;
        if (n.ooxml && !n.text.empty() && (n.text.front() == L' ' || n.text.back() == L' ')) {
            std::string tag = p.xml.substr(n.tagStart, n.start - n.tagStart);
            auto [offset, size] = AttributeSpan(tag, "xml:space");
            if (offset == tag.npos) tag.insert(tag.size() - 1, " xml:space=\"preserve\"");
            else tag.replace(offset, size, "preserve");
            if (n.tagStart >= at) {
                out.append(p.xml, at, n.tagStart - at);
                out += tag;
                at = n.start;
            }
        }
        out.append(p.xml, at, contentStart - at);
        out += n.ooxml ? XmlEncode(n.text) : EncodeOdt(n.text);
        at = n.end;
    }
    out.append(p.xml, at, end - at);
    return out;
}

#include "edit_office_cells.h"

// ------------------------------------------------------------------ properties
struct Prop { const char* ooxml; const char* odf; const wchar_t* label; };
const Prop kProps[] = {
    {"dc:title", "dc:title", L"Title"},
    {"dc:subject", "dc:subject", L"Subject"},
    {"dc:creator", "meta:initial-creator", L"Author"},
    {"cp:keywords", "meta:keyword", L"Keywords"},
    {"cp:category", nullptr, L"Category"},
    {"dc:description", "dc:description", L"Comments"},
};
constexpr int kNumProps = 6;

std::wstring GetElem(const std::string& xml, const char* tag) {
    if (!tag) return {};
    std::string open = std::string("<") + tag, close = std::string("</") + tag + ">";
    size_t i = xml.find(open);
    while (i != std::string::npos && !TagIs(xml, i, tag)) i = xml.find(open, i + 1);
    if (i == std::string::npos) return {};
    size_t gt = xml.find('>', i);
    if (gt == std::string::npos || xml[gt - 1] == '/') return {};
    size_t e = xml.find(close, gt);
    return e == std::string::npos ? std::wstring() : XmlDecode(xml.substr(gt + 1, e - gt - 1));
}

void SetElem(std::string& xml, const char* tag, const std::wstring& v, const char* rootClose) {
    if (!tag) return;
    std::string open = std::string("<") + tag, close = std::string("</") + tag + ">";
    size_t i = xml.find(open);
    while (i != std::string::npos && !TagIs(xml, i, tag)) i = xml.find(open, i + 1);
    if (i != std::string::npos) {
        size_t gt = xml.find('>', i);
        if (gt == std::string::npos) return;
        if (xml[gt - 1] == '/') {   // <dc:title/>
            xml.replace(gt - 1, 2, ">" + XmlEncode(v) + close);
            return;
        }
        size_t e = xml.find(close, gt);
        if (e != std::string::npos) xml.replace(gt + 1, e - gt - 1, XmlEncode(v));
        return;
    }
    if (v.empty()) return;
    size_t rc = xml.rfind(rootClose);
    if (rc == std::string::npos) return;
    std::string prefix(tag, strchr(tag, ':') - tag);
    const char* ns = prefix == "dc" ? "http://purl.org/dc/elements/1.1/" :
                     prefix == "cp" ? "http://schemas.openxmlformats.org/package/2006/metadata/core-properties" :
                                      "urn:oasis:names:tc:opendocument:xmlns:meta:1.0";
    xml.insert(rc, std::string("<") + tag + " xmlns:" + prefix + "=\"" + ns + "\">" + XmlEncode(v) + close);
}

// ------------------------------------------------------------------ matches
struct Match {
    size_t part, row, first, last, start, end;
    std::wstring before, hit, after;
    bool locked = false, checked = false;
};

bool IsWord(wchar_t c) { return IsCharAlphaNumericW(c) || c == L'_'; }

constexpr float kPad = ui::Tok::S4, kFieldH = ui::Tok::Ctl, kRowH = 86.f;

class OfficeEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Document; }

    Kind DocKind() const {
        std::wstring e = packageExt_;
        if (e == L"xlsx" || e == L"xlsm" || e == L"xltx") return Kind::Excel;
        if (e == L"pptx" || e == L"pptm" || e == L"ppsx" || e == L"potx") return Kind::Slides;
        if (e == L"odt") return Kind::Odt;
        return Kind::Word;
    }
    bool TextPart(const std::wstring& n) const {
        auto numbered = [&](std::wstring_view prefix) {
            std::wstring_view name(n);
            if (!name.starts_with(prefix) || !name.ends_with(L".xml")) return false;
            auto digits = name.substr(prefix.size(), name.size() - prefix.size() - 4);
            return !digits.empty() && digits.find_first_not_of(L"0123456789") == digits.npos;
        };
        switch (DocKind()) {
        case Kind::Word:
            return n == L"word/document.xml" || n == L"word/footnotes.xml" || n == L"word/endnotes.xml" ||
                   numbered(L"word/header") || numbered(L"word/footer");
        case Kind::Excel:
            return n == L"xl/sharedStrings.xml" || numbered(L"xl/worksheets/sheet");
        case Kind::Slides:
            return numbered(L"ppt/slides/slide") || numbered(L"ppt/notesSlides/notesSlide");
        case Kind::Odt:
            return n == L"content.xml" || n == L"styles.xml";
        }
        return false;
    }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        auto zr = std::make_shared<zipw::ZipReader>();
        auto parts = std::make_shared<std::vector<Part>>();
        auto meta = std::make_shared<Part>();
        auto outline = std::make_shared<Outline>();
        std::wstring path = Path();
        packageExt_ = Ext();
        inputPath_ = path;
        auto policy = std::make_shared<PackagePolicy>();
        policy->macros = packageExt_ == L"docm" || packageExt_ == L"dotm" || packageExt_ == L"xlsm" || packageExt_ == L"pptm";
        Kind kind = DocKind();
        RunJob(L"Opening", [this, zr, parts, meta, path, kind, policy, outline](Job& j, std::wstring& e) {
                if (!zr->Open(path, e)) { e = L"not an Office package (" + e + L")"; return false; }
                auto attributes = GetFileAttributesW(path.c_str());
                policy->readOnlyFile = attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_READONLY);
                const wchar_t* metaName = kind == Kind::Odt ? L"meta.xml" : L"docProps/core.xml";
                auto& es = zr->Entries();
                std::set<std::wstring> names;
                uint64_t editableBytes = 0;
                bool unmapped = false;
                for (size_t i = 0; i < es.size(); ++i) {
                    if (j.Cancelled()) { e = L"cancelled"; return false; }
                    const auto name = ToLower(es[i].name);
                    if (!names.insert(name).second) { e = L"ambiguous duplicate package part: " + es[i].name; return false; }
                    if (name.starts_with(L"_xmlsignatures/") || name.starts_with(L"package/services/digital-signature/") ||
                        (name.starts_with(L"meta-inf/") && name.ends_with(L"signatures.xml"))) policy->signatures = true;
                    if (name.starts_with(L"basic/") || name.starts_with(L"scripts/") || name.ends_with(L"/vbaproject.bin"))
                        policy->macros = true;
                    if ((es[i].flags & 1) || (es[i].csize > es[i].usize && es[i].csize - es[i].usize > (8ull << 20))) {
                        e = L"Use the owning app for this encrypted or unsupported package."; return false;
                    }
                    if (name == L"word/settings.xml" || name == L"xl/workbook.xml" || name == L"ppt/presentation.xml") {
                        std::string settings;
                        if (!zr->ExtractToMemory(es[i], settings, e, 8ull << 20) || !policy->Inspect(settings, j)) {
                            e = L"Could not check document protection in " + es[i].name; return false;
                        }
                    }
                    if (name == L"[content_types].xml" || name == L"meta-inf/manifest.xml") {
                        std::string index;
                        if (!zr->ExtractToMemory(es[i], index, e, 8ull << 20)) return false;
                        if (index.find("digital-signature") != index.npos) policy->signatures = true;
                        if (index.find("vbaProject") != index.npos || index.find("macroEnabled") != index.npos)
                            policy->macros = true;
                        if (index.find("manifest:encryption-data") != index.npos) {
                            e = L"open encrypted documents in their owning app"; return false;
                        }
                    }
                    if (kind == Kind::Excel && name.starts_with(L"xl/worksheets/") && name.ends_with(L".xml") &&
                        !TextPart(es[i].name)) unmapped = true;
                    bool isMeta = es[i].name == metaName;
                    if (!isMeta && !TextPart(es[i].name)) continue;
                    if (es[i].usize > (32ull << 20) || (editableBytes += es[i].usize) > (64ull << 20)) {
                        e = L"editable content exceeds the Quick Edit limit; open in the document app"; return false;
                    }
                    Part p;
                    p.name = es[i].name;
                    if (!zr->ExtractToMemory(es[i], p.xml, e)) return false;
                    if (!policy->Inspect(p.xml, j) || p.xml.find('\0') != p.xml.npos ||
                        (!p.xml.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p.xml.data(), int(p.xml.size()), nullptr, 0))) {
                        e = L"Quick Edit requires well-formed UTF-8 XML in " + p.name; return false;
                    }
                    if (isMeta) { *meta = std::move(p); continue; }
                    if (kind != Kind::Excel && !DocumentRuns(p, kind, j)) { e = L"Unsupported document structure."; return false; }
                    parts->push_back(std::move(p));
                }
                const wchar_t* mainPart = kind == Kind::Word ? L"word/document.xml" : kind == Kind::Excel ? L"xl/workbook.xml" :
                                          kind == Kind::Slides ? L"ppt/presentation.xml" : L"content.xml";
                if (!names.contains(mainPart)) { e = L"the main document part is missing"; return false; }
                // reading order: body first, then headers / footers / notes; slides by number
                std::stable_sort(parts->begin(), parts->end(), [](const Part& a, const Part& b) {
                    auto rank = [](const std::wstring& n) {
                        if (n == L"word/document.xml" || n == L"content.xml" || n == L"xl/sharedStrings.xml") return 0;
                        if (n.find(L"slides/slide") != std::wstring::npos) return 1;
                        return 2;
                    };
                    int ra = rank(a.name), rb = rank(b.name);
                    if (ra != rb) return ra < rb;
                    return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
                });
                OrderParts(*zr, kind, *parts);
                if (kind == Kind::Excel && !IndexWorkbook(*parts, j, e, unmapped)) return false;
                if (kind == Kind::Slides) MapNotes(*zr, *parts, j);
                return IndexPassages(*parts, *outline, j);
            },
            [this, zr, parts, meta, policy, outline](bool ok, bool, const std::wstring& e) {
                if (!ok) { Note(L"Couldn't open " + FileName() + L": " + e, true); failed_ = true; }
                else {
                    policy_ = *policy;
                    zr_ = zr;
                    parts_ = std::move(*parts);
                    meta_ = std::move(*meta);
                    for (int i = 0; i < kNumProps; ++i) {
                        props_[i] = GetElem(meta_.xml, DocKind() == Kind::Odt ? kProps[i].odf : kProps[i].ooxml);
                        if (DocKind() == Kind::Odt && i == 2 && props_[i].empty()) props_[i] = GetElem(meta_.xml, "dc:creator");
                        origProps_[i] = props_[i];
                        fields_[i].Set(props_[i]);
                    }
                    outline_ = std::move(*outline);
                    for (size_t i = 0; i < outline_.rows.size(); ++i)
                        if (outline_.rows[i].limit) { current_ = i; break; }
                    Log(L"edit.office: %s %zu parts, %zu text runs, %zu chars", FileName().c_str(), parts_.size(), RunCount(), outline_.chars);
                }
                loaded_ = true;
                RebuildPanel();
                ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
        return true;
    }
    size_t RunCount() const { size_t n = 0; for (auto& p : parts_) n += p.nodes.size(); return n; }

    // ------------------------------------------------------------------ search
#include "edit_office_search.h"

    void SetProp(int i, const std::wstring& v, bool merge) {
        std::wstring old = props_[i];
        if (old == v) return;
        props_[i] = v;
        PushUndo(kProps[i].label, [this, i, old] { props_[i] = old; fields_[i].Set(old); Invalidate(); },
                 [this, i, v] { props_[i] = v; fields_[i].Set(v); Invalidate(); }, merge ? L"prop" + std::to_wstring(i) : L"");
    }
    void ClearPersonal() {
        std::wstring old[kNumProps];
        for (int i = 0; i < kNumProps; ++i) old[i] = props_[i];
        bool before = clearPersonal_;
        props_[2].clear();
        fields_[2].Set(L"");
        clearPersonal_ = true;
        std::vector<std::wstring> ov(old, old + kNumProps);
        PushUndo(L"Clear personal info",
                 [this, ov, before] { for (int i = 0; i < kNumProps; ++i) { props_[i] = ov[i]; fields_[i].Set(ov[i]); } clearPersonal_ = before; RebuildPanel(); },
                 [this] { props_[2].clear(); fields_[2].Set(L""); clearPersonal_ = true; RebuildPanel(); });
        RebuildPanel();
        Invalidate();
    }

#include "edit_office_reader.h"
#include "edit_office_correct_ui.h"

    // ------------------------------------------------------------------ panel
    std::wstring PanelTitle() override {
        switch (DocKind()) {
        case Kind::Excel: return L"Workbook";
        case Kind::Slides: return L"Presentation";
        default: return L"Document";
        }
    }
    void SummaryPanel(Panel& p) const {
        bool metaChanged = clearPersonal_ || !std::equal(std::begin(props_), std::end(props_), std::begin(origProps_));
        bool odt = DocKind() == Kind::Odt;
        size_t count = metaChanged ? (meta_.name.empty() ? (odt ? 2 : 3) : 1) : 0;
        for (const auto& part : parts_) count += part.changes != part.sharedOnly;
        if (sharedEdits_) ++count;
        if (!count) return;
        p.Section(Format(L"%zu changed part%s", count, count == 1 ? L"" : L"s"));
        if (metaChanged) {
            p.Label(odt ? L"meta.xml" : L"docProps/core.xml");
            if (meta_.name.empty()) p.Label(odt ? L"META-INF/manifest.xml" : L"[Content_Types].xml and _rels/.rels");
        }
        size_t shown = 0;
        if (sharedEdits_) p.Label(L"xl/sharedStrings.xml");
        for (const auto& part : parts_) if (part.changes != part.sharedOnly) {
            if (++shown > 8) { p.Label(L"More changed parts in this document"); break; }
            p.Label(part.name);
        }
        p.Label(L"Pluto checks package links and changed XML before saving the copy.");
    }
    void BuildPanel(Panel& p) override {
        if (!loaded_ || failed_) return;
        if (correcting_) { CorrectionPanel(p); return; }
        if (!policy_.protectedContent) p.Dropdown(L"View", {L"Read", L"Find and replace", L"Properties"}, int(view_),
                   [this](int v) { SwitchView(View(v)); });
        if (policy_.CopyOnly()) p.Label(policy_.Message(), false);
        if (view_ != View::Properties) SectionsPanel(p);
        if (view_ == View::Read) BrowsePanel(p);
        if (view_ == View::Replace) {
            FindPanel(p);
        }
        if (DocKind() == Kind::Slides) SlideChangesPanel(p);
        SummaryPanel(p);
        if (view_ != View::Properties) return;
        p.Section(L"Privacy");
        p.Buttons({{0, L"Clear personal info", [this] { ClearPersonal(); }, false, !clearPersonal_ || !props_[2].empty()}});
        if (clearPersonal_) p.Label(L"Author and \"last modified by\" are removed when you save.");
        p.Label(L"Use the original app for layout, charts, formulas and scripts.");
    }

    // ------------------------------------------------------------------ canvas
    int StartField() const { return view_ == View::Properties ? 0 : kNumProps; }
    int EndField() const { return view_ == View::Replace ? FieldCount() : kNumProps; }
    bool ReadOnly(int f) const { return f >= 0 && f < kNumProps && DocKind() == Kind::Odt && !kProps[f].odf; }
    int FieldCount() const { return kNumProps + 2; }   // properties + find + replace
    D2D1_RECT_F FieldRect(int i) const {
        float w = (viewW_ - kPad * 4) / 3;
        if (i < kNumProps) {
            float x = kPad + (i % 3) * (w + kPad), y = 52.f + (i / 3) * 58.f;
            return D2D1::RectF(x, y, x + w, y + kFieldH);
        }
        float w2 = (viewW_ - kPad * 3) / 2;
        float x = kPad + (i - kNumProps) * (w2 + kPad), y = 52.f;
        return D2D1::RectF(x, y, x + w2, y + kFieldH);
    }
    float ListTop() const { return FieldRect(kNumProps).bottom + 24.f; }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        viewW_ = rc.right;
        viewH_ = rc.bottom;
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        if (failed_) { p.Text(L"This file couldn't be opened", D2D1::RectF(0, 60, viewW_, 90), 14.f, th.textDim, 1); return; }
        if (view_ == View::Read) {
            DrawPassages(p, dc);
            if (correcting_) correction_.Draw(p, dc, DWrite(), CorrectionRect(), L"Correct text");
            return;
        }
        for (int i = StartField(); i < EndField(); ++i) {
            D2D1_RECT_F r = FieldRect(i);
            const wchar_t* label = i < kNumProps ? kProps[i].label : i == kNumProps ? L"Find" : L"Replace with";

            p.Text(label, D2D1::RectF(r.left, r.top - 21, r.right, r.top - 2), 12.f, th.textDim);
            bool unsupported = i < kNumProps && DocKind() == Kind::Odt && !kProps[i].odf;
            fields_[i].Draw(p, dc, DWrite(), r, unsupported ? L"(not in OpenDocument)" : L"");
        }
        if (view_ == View::Properties) return;
        float top = ListTop();
        std::wstring head = ResultSummary();
        p.Text(head, D2D1::RectF(kPad, top, viewW_ - kPad, top + 24), 12.f, th.textDim);
        listTop_ = top + 28;
        scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, matches_.size() * kRowH - (viewH_ - listTop_)));
        dc->PushAxisAlignedClip(D2D1::RectF(0, listTop_, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        size_t first = (size_t)(scroll_ / kRowH);
        float y = listTop_ - std::fmod(scroll_, kRowH);
        for (size_t i = first; i < matches_.size() && y < viewH_; ++i, y += kRowH) {
            const Match& m = matches_[i];
            D2D1_RECT_F card = D2D1::RectF(kPad, y + 2, viewW_ - kPad, y + kRowH - 4);
            DrawMatch(p, card, m, i);
        }
        dc->PopAxisAlignedClip();
    }
    static std::wstring PartLabel(const std::wstring& n) {
        if (n == L"word/document.xml" || n == L"content.xml") return L"Body";
        if (n.find(L"header") != std::wstring::npos) return L"Header";
        if (n.find(L"footer") != std::wstring::npos) return L"Footer";
        if (n.find(L"footnotes") != std::wstring::npos) return L"Footnote";
        if (n.find(L"endnotes") != std::wstring::npos) return L"Endnote";
        if (n == L"styles.xml") return L"Header / footer";
        if (n == L"xl/sharedStrings.xml") return L"Cells";
        if (n.find(L"worksheets/") != std::wstring::npos) return L"Cells (" + NameOf(n).substr(0, NameOf(n).size() - 4) + L")";
        if (n.find(L"notesSlide") != std::wstring::npos) return L"Notes " + Digits(n);
        if (n.find(L"slides/slide") != std::wstring::npos) return L"Slide " + Digits(n);
        return NameOf(n);
    }
    static std::wstring Digits(const std::wstring& s) { std::wstring d; for (wchar_t c : s) if (iswdigit(c)) d += c; return d; }

    int FieldAt(D2D1_POINT_2F pt) const {
        for (int i = StartField(); i < EndField(); ++i) if (ui::InRect(FieldRect(i), pt)) return i;
        return -1;
    }
    void Focus(int i) { for (int k = 0; k < FieldCount(); ++k) fields_[k].focused = k == i; focus_ = i; Invalidate(); }
    void FieldChanged(int i) {
        if (i < kNumProps) { SetProp(i, fields_[i].text, true); RebuildPanel(); return; }
        if (i == kNumProps) { find_ = fields_[i].text; ClearResults(); }
        else replace_ = fields_[i].text;
        RebuildPanel();
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_ || failed_) return false;
        if (correcting_) {
            if (msg == WM_LBUTTONDOWN && correction_.Hit(pt)) correction_.MouseAt(pt, true, (wp & MK_SHIFT) != 0);
            if (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON)) correction_.MouseAt(pt, false, true);
            Invalidate();
            return true;
        }
        if (view_ == View::Read) {
            if (msg == WM_MOUSEWHEEL) {
                StepPassage(GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1);
                return true;
            }
            if (msg == WM_LBUTTONDOWN) {
                for (auto it = visible_.rbegin(); it != visible_.rend(); ++it)
                    if (pt.y >= it->first) { Jump(int(it->second)); break; }
                return true;
            }
            return false;
        }
        if (msg == WM_MOUSEWHEEL) { scroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * kRowH * 2; Invalidate(); return true; }
        if (msg == WM_LBUTTONDOWN) {
            if (view_ == View::Replace && pt.y >= listTop_ && pt.x >= kPad && pt.x <= viewW_ - kPad) {
                size_t i = size_t((pt.y - listTop_ + scroll_) / kRowH);
                if (i < matches_.size()) { Focus(-1); PickMatch(i, pt.x < kPad + 46 || (wp & MK_CONTROL)); return true; }
            }
            int f = FieldAt(pt);
            bool ro = f >= 0 && f < kNumProps && DocKind() == Kind::Odt && !kProps[f].odf;
            Focus(ro ? -1 : f);
            if (f >= 0 && !ro) { fields_[f].MouseAt(pt, true, (wp & MK_SHIFT) != 0); drag_ = f; }
            return true;
        }
        if (msg == WM_MOUSEMOVE && drag_ >= 0 && (wp & MK_LBUTTON)) { fields_[drag_].MouseAt(pt, false, true); Invalidate(); return true; }
        if (msg == WM_LBUTTONUP) { drag_ = -1; return true; }
        return false;
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        static HCURSOR beam = LoadCursorW(nullptr, IDC_IBEAM);
        if (correcting_) return correction_.Hit(pt) ? beam : nullptr;
        return FieldAt(pt) >= 0 ? beam : nullptr;
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (failed_ || !loaded_) return false;
        if (correcting_) {
            if (vk == VK_RETURN) ApplyCorrection();
            else if (vk == VK_ESCAPE) EndCorrection();
            else {
                bool changed = false;
                correction_.Key(vk, ctrl, shift, Hwnd(), &changed);
                Invalidate();
            }
            return true;
        }
        if (!policy_.protectedContent && keys::Is(L"doc.find", vk, ctrl, shift)) { SwitchView(View::Replace); fields_[kNumProps].SelectAll(); return true; }
        if (view_ == View::Read) {
            if (vk == VK_HOME) Jump(0);
            else if (vk == VK_END) Jump(int(outline_.rows.size()) - 1);
            else if (vk == VK_DOWN || vk == VK_UP) StepPassage(vk == VK_DOWN ? 1 : -1);
            else if (vk == VK_NEXT || vk == VK_PRIOR)
                StepPassage((vk == VK_NEXT ? 1 : -1) * std::max(1, int(visible_.size()) - 1));
            else return false;
            return true;
        }
        if (view_ == View::Replace) {
            if (keys::Is(L"doc.find_next", vk, ctrl, shift)) { StepMatch(1); return true; }
            if (keys::Is(L"doc.find_prev", vk, ctrl, shift)) { StepMatch(-1); return true; }
            if (vk == VK_RETURN) { if (!searched_) Search(); else StepMatch(1); return true; }
            if (focus_ < 0 && (vk == VK_UP || vk == VK_DOWN)) { StepMatch(vk == VK_UP ? -1 : 1); return true; }
        }
        if (vk == VK_TAB) {
            int first = StartField(), count = EndField() - first;
            int f = focus_ < 0 ? first + (shift ? 0 : count - 1) : focus_;
            do { f = first + (f - first + (shift ? count - 1 : 1)) % count; } while (ReadOnly(f));
            Focus(f); fields_[f].SelectAll(); return true;
        }
        if (focus_ < 0) return false;
        if (vk == VK_ESCAPE) { Focus(-1); return true; }
        if (ctrl && (vk == 'Z' || vk == 'Y' || vk == 'S')) return false;
        bool changed = false;
        bool used = fields_[focus_].Key(vk, ctrl, shift, Hwnd(), &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }
    bool OnChar(wchar_t ch) override {
        if (correcting_) {
            bool changed = false;
            correction_.Char(ch, &changed);
            Invalidate();
            return true;
        }
        if (focus_ < 0) return false;
        bool changed = false;
        bool used = fields_[focus_].Char(ch, &changed);
        if (changed) FieldChanged(focus_);
        if (used) Invalidate();
        return used;
    }
    std::wstring StatusText() override {
        if (!loaded_ || failed_) return {};
        return Format(L"%zu part%s  ·  %zu passage%s  ·  %zu match%s", parts_.size(), parts_.size() == 1 ? L"" : L"s",
                      outline_.rows.size(), outline_.rows.size() == 1 ? L"" : L"s", matches_.size(), matches_.size() == 1 ? L"" : L"es");
    }

    // ------------------------------------------------------------------ saving
    std::vector<SaveFormat> SaveFormats() override {
        std::wstring e = packageExt_;
        std::wstring up = e;
        for (auto& c : up) c = (wchar_t)towupper(c);
        return {{up + L" document (same type)", e}, {L"Plain text", L"txt"}};
    }
    bool NewCopyOnly() const override { return policy_.CopyOnly(); }
    const wchar_t* SaveBlockedReason() const override {
        if (correcting_) return L"Apply or cancel the correction before saving.";
        if (failed_) return L"Could not open this package.";
        return policy_.protectedContent ? L"Protected document. Use the original app to edit." : nullptr;
    }
    int FormatForExt(const std::wstring& ext) override { return failed_ ? -1 : ext == L"txt" ? 1 : ext == packageExt_ ? 0 : -1; }

    std::wstring PlainText() const {
        std::wstring s;
        for (auto& p : parts_) {
            if (PartLabel(p.name) != L"Body" && p.name.find(L"slides/slide") == std::wstring::npos &&
                p.name != L"xl/sharedStrings.xml" && !p.name.starts_with(L"xl/worksheets/")) continue;
            int last = -1;
            for (auto& n : p.nodes) {
                if (n.para != last && last != -1) s += L"\r\n";
                last = n.para;
                s += n.text;
            }
            s += L"\r\n\r\n";
        }
        return s;
    }

    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (!loaded_ || failed_) { err = L"nothing to save"; return {}; }
        if (ExtOf(r.path) != (r.format == 1 ? L"txt" : packageExt_)) {
            err = L"choose the original document type or a plain text export"; return {};
        }
        if (auto reason = SaveBlockedReason()) { err = reason; return {}; }
        // The shared DocumentSave job excludes input and joins before Close.
        return [this, plain = r.format == 1](const std::wstring& tmp, Job& job, std::wstring& e) {
            if (plain) return doc::WriteFileBytes(tmp, "\xEF\xBB\xBF" + ToUtf8(PlainText()), e);
            return WriteDocument(tmp, job, e);
        };
    }
    bool WriteDocument(const std::wstring& tmp, Job& j, std::wstring& err) {
        Modified changed;
        if (DocKind() == Kind::Excel) {
            if (!WriteWorkbook(parts_, changed, j, err)) return false;
        } else for (const auto& p : parts_) {
            if (j.Cancelled()) return false;
            if (p.changes) changed[p.name] = Rebuild(p, p.nodes, 0, p.nodes.size(), 0, p.xml.size());
        }
        bool odt = DocKind() == Kind::Odt;
        bool propsChanged = clearPersonal_;
        for (int i = 0; i < kNumProps; ++i) if (props_[i] != origProps_[i]) propsChanged = true;
        if (propsChanged && !meta_.name.empty()) {
            if (meta_.xml.find("<!--") != meta_.xml.npos || meta_.xml.find("<![CDATA[") != meta_.xml.npos) {
                err = L"open this document in its owning app to edit complex metadata"; return {};
            }
            std::string x = meta_.xml;
            const char* root = odt ? "</office:meta>" : "</cp:coreProperties>";
            for (int i = 0; i < kNumProps; ++i) {
                const char* tag = odt ? kProps[i].odf : kProps[i].ooxml;
                if (props_[i] != origProps_[i] || (i == 2 && clearPersonal_)) SetElem(x, tag, props_[i], root);
            }
            if (clearPersonal_) {
                SetElem(x, odt ? "dc:creator" : "cp:lastModifiedBy", L"", root);
                if (odt) SetElem(x, "meta:initial-creator", L"", root);
            }
            for (int i = 0; i < kNumProps; ++i) {
                auto tag = odt ? kProps[i].odf : kProps[i].ooxml;
                if (tag && props_[i] != origProps_[i] && GetElem(x, tag) != props_[i]) {
                    err = L"open this document in its owning app to change these properties"; return {};
                }
            }
            changed[meta_.name] = std::move(x);
        }
        // No properties part yet: create one and register it (content types + package relationship / manifest).
        std::vector<std::pair<std::wstring, std::string>> added;
        bool createMeta = propsChanged && meta_.name.empty();
        std::wstring vals[kNumProps];
        for (int i = 0; i < kNumProps; ++i) vals[i] = props_[i];
        if (createMeta) {
            std::string x;
            if (odt) {
                x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-meta xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\" "
                    "xmlns:meta=\"urn:oasis:names:tc:opendocument:xmlns:meta:1.0\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                    "office:version=\"1.2\"><office:meta>";
                for (int i = 0; i < kNumProps; ++i)
                    if (kProps[i].odf && !vals[i].empty()) x += std::string("<") + kProps[i].odf + ">" + XmlEncode(vals[i]) + "</" + kProps[i].odf + ">";
                x += "</office:meta></office:document-meta>";
                added.push_back({L"meta.xml", x});
            } else {
                x = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n<cp:coreProperties "
                    "xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" "
                    "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:dcterms=\"http://purl.org/dc/terms/\" "
                    "xmlns:dcmitype=\"http://purl.org/dc/dcmitype/\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">";
                for (int i = 0; i < kNumProps; ++i)
                    if (!vals[i].empty()) x += std::string("<") + kProps[i].ooxml + ">" + XmlEncode(vals[i]) + "</" + kProps[i].ooxml + ">";
                x += "</cp:coreProperties>";
                added.push_back({L"docProps/core.xml", x});
            }
        }
        auto zr = zr_;
        auto& e = err;
        if (createMeta) {
            // patch the package index so the new part is found
            auto patch = [&](const wchar_t* name, const char* closeTag, const std::string& ins) {
                for (auto& en : zr->Entries()) {
                    if (en.name != name) continue;
                    std::string x;
                    if (!zr->ExtractToMemory(en, x, e)) return false;
                    if (x.find("rIdPlutoCore") != x.npos || x.find(odt ? "meta.xml" : "docProps/core.xml") != x.npos ||
                        (en.name == L"_rels/.rels" && x.find("metadata/core-properties") != x.npos)) {
                        e = L"existing package registration needs the owning app"; return false;
                    }
                    size_t at = x.rfind(closeTag);
                    if (at == std::string::npos) { e = L"unsupported package index in " + en.name; return false; }
                    x.insert(at, ins);
                    changed[name] = x;
                    return true;
                }
                e = L"missing package index: " + std::wstring(name); return false;
            };
            if (odt) {
                if (!patch(L"META-INF/manifest.xml", "</manifest:manifest>",
                      "<manifest:file-entry manifest:full-path=\"meta.xml\" manifest:media-type=\"text/xml\"/>")) return false;
            } else {
                if (!patch(L"[Content_Types].xml", "</Types>",
                      "<Override PartName=\"/docProps/core.xml\" ContentType=\"application/vnd.openxmlformats-package.core-properties+xml\"/>")) return false;
                if (!patch(L"_rels/.rels", "</Relationships>",
                      "<Relationship Id=\"rIdPlutoCore\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties\" Target=\"docProps/core.xml\"/>")) return false;
            }
        }
        for (const auto& [name, xml] : changed) if (!ValidXml(xml)) { e = L"could not validate " + name; return false; }
        for (const auto& [name, xml] : added) if (!ValidXml(xml)) { e = L"could not validate " + name; return false; }
        zipw::ZipWriter w;
        if (!w.Create(tmp, e)) return false;
        auto& es = zr->Entries();
        for (size_t i = 0; i < es.size(); ++i) {
            j.Progress(float(i) / es.size());
            if (j.Cancelled()) { e = L"cancelled"; return false; }
            auto it = changed.find(es[i].name);
            bool ok = it == changed.end() ? w.AddRaw(*zr, es[i], e) : w.AddData(es[i].name, it->second, true, nullptr, e);
            if (!ok) return false;
        }
        for (auto& [name, data] : added) if (!w.AddData(name, data, true, nullptr, e)) return false;
        return w.Finish(e) && VerifyDocument(tmp, *zr, changed, added, DocKind(), j, e);
    }
    void OnSaved(const SaveRequest& r) override {
        // Keep the input package as the immutable basis for cumulative edits. A text export
        // has no ZIP directory, and reopening a large package here would block the UI thread.
        RebuildPanel();
    }
    void OnClose() override { parts_.clear(); zr_.reset(); History().Clear(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"policy") return policy_.Message();
        if (cmd.starts_with(L"correction=") && correcting_) { correction_.Set(cmd.substr(11)); return L"entered"; }
        if (cmd == L"navigator") return NavigatorInfo();
        if (policy_.protectedContent) return L"protected";
        size_t eq = cmd.find(L'=');
        if (eq != std::wstring::npos) {
            std::wstring k = cmd.substr(0, eq), v = cmd.substr(eq + 1);
            if (k == L"find") { SwitchView(View::Replace); fields_[kNumProps].Set(v); FieldChanged(kNumProps); Search(); return Info(); }
            if (k == L"replace") { fields_[kNumProps + 1].Set(v); FieldChanged(kNumProps + 1); return Info(); }
            for (int i = 0; i < kNumProps; ++i) if (_wcsicmp(k.c_str(), kProps[i].label) == 0) { fields_[i].Set(v); FieldChanged(i); return Info(); }
        }
        if (cmd == L"replace_all") { ApplyMatches(Scope::All); return Info(); }
        if (cmd == L"results") return ResultSummary();
        if (cmd == L"stale_index") { ++revision_; return L"simulated stale results"; }
        if (cmd.starts_with(L"pick=") || cmd.starts_with(L"check=")) {
            size_t index = size_t(_wtoi(cmd.c_str() + eq + 1)) - 1;
            if (index >= matches_.size()) return L"FAIL bad result";
            Focus(-1);
            PickMatch(index, cmd.starts_with(L"check="));
            return ResultSummary();
        }
        if (cmd == L"clear_personal") { ClearPersonal(); return Info(); }
        if (cmd == L"info") return Info();
        if (cmd.rfind(L"expect:matches=", 0) == 0) {
            size_t n = (size_t)_wtoi(cmd.c_str() + 15);
            return Format(L"%s matches %zu", matches_.size() == n ? L"PASS" : L"FAIL", matches_.size());
        }
        if (cmd.rfind(L"expect:text~", 0) == 0) {
            std::wstring want = cmd.substr(12);
            return PlainText().find(want) != std::wstring::npos ? L"PASS contains " + want : L"FAIL missing " + want;
        }
        return L"unknown command " + cmd;
    }
    std::wstring Info() {
        std::wstring s = Format(L"%zu parts, %zu runs, %zu matches; title \"%s\" author \"%s\"", parts_.size(), RunCount(), matches_.size(),
                                props_[0].c_str(), props_[2].c_str());
        if (!matches_.empty()) s += L"; first: " + matches_[0].before + L"[" + matches_[0].hit + L"]" + matches_[0].after;
        return s;
    }

private:
    PackagePolicy policy_;
    std::wstring packageExt_, inputPath_;
    std::shared_ptr<zipw::ZipReader> zr_;
    std::vector<Part> parts_;
    Part meta_;
    std::wstring props_[kNumProps], origProps_[kNumProps];
    TextField fields_[kNumProps + 2];
    std::wstring find_, replace_;
    bool matchCase_ = false, wholeWord_ = false, clearPersonal_ = false;
    std::vector<Match> matches_;
    int focus_ = -1, drag_ = -1;
    bool loaded_ = false, failed_ = false;
    float viewW_ = 900, viewH_ = 600, listTop_ = 300, scroll_ = 0;
};

bool MatchOffice(const FileInfo& f) {
    if (f.isDir) return false;
    static const wchar_t* e[] = {L"docx", L"docm", L"dotx", L"dotm", L"xlsx", L"xlsm", L"xltx", L"pptx", L"pptm", L"ppsx", L"potx", L"odt"};
    for (auto* x : e) if (f.ext == x) return true;
    return false;
}

} // namespace

void RegisterOfficeEditor() {
    RegisterEditor({L"edit.office", L"Office", L"docx docm dotx dotm xlsx xlsm xltx pptx pptm ppsx potx odt",
                    L"Read text by section, sheet or slide. Find and replace supported passages (body, headers / footers, "
                    L"notes, slides, cells; matches across formatting runs; match case, whole words), document properties "
                    L"(title, subject, author, keywords, category, comments), clear personal info, save as plain text. "
                    L"Formatting, images and all other content are copied unchanged.",
                    MatchOffice, [](const EditorContext& c) { return Launch(std::make_unique<OfficeEditor>(), c); }});
}

} // namespace glimpse::edit
