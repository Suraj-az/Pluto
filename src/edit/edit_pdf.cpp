// Pluto - Quick Edit: PDF editor. Pages (rotate, delete, reorder by drag, insert another PDF, extract) and
// simple markup (text box, highlight, freehand ink, rectangle, line, arrow, cover box).
//
// The edit model is a list of page references (source document + page index + extra rotation) with the
// markup in "display space" (points, origin top-left of the page as shown). Nothing touches PDFium until
// rendering or saving; Save builds a new document from the references (FPDF_ImportPagesByIndex), applies the
// rotations, turns the markup into ordinary page objects (paths / text with an embedded Arial, visible in every
// viewer) and writes it with FPDF_SaveAsCopy. Undo = model snapshots (they're small).
//
// PDFium is not thread-safe: every call runs on the docs module's PDF engine thread (docs::PdfEngineRun).
// NOTE: in a normal save the cover box only paints over the page - the text underneath stays in the file. Taking it out for good
// is its own command with its own file (edit_pdf_redact.h).
#ifdef GLIMPSE_WITH_DOCS
#include "edit/edit_doc.h"
#include "edit/edit_copy_review.h"
#include "edit/edit_save.h"
#include "edit/edit_image.h"
#include "edit/edit_quick.h"
#include "files/fil_extract.h"
#include "core/menu.h"
#ifdef GLIMPSE_WITH_IMAGE
#include "image/img_common.h"
#endif
#include <fpdf_text.h>
#include <fpdf_doc.h>
#include <fpdfview.h>
#include <fpdf_edit.h>
#include <fpdf_ppo.h>
#include <fpdf_save.h>
#include <fpdf_signature.h>
#include <fpdf_catalog.h>
#include <fpdf_formfill.h>
#include <fpdf_attachment.h>
#include <fpdf_annot.h>
#include <fpdf_flatten.h>
#include <fpdf_javascript.h>
#include <shobjidl.h>
#include <algorithm>
#include <array>
#include <set>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <windowsx.h>

namespace glimpse::docs {
void PdfEngineRun(std::function<void()> fn, bool low);   // doc_pdf.cpp
bool PdfEngineEnsure(std::wstring& err);
}

namespace glimpse::edit {
namespace {
using namespace doc;

// ---------------------------------------------------------------------------------------------- PDFium
struct Api {
#define F(name) decltype(&::name) name = nullptr
    F(FPDF_LoadCustomDocument); F(FPDF_CloseDocument); F(FPDF_GetPageCount); F(FPDF_GetPageSizeByIndexF); F(FPDF_LoadPage);
    F(FPDF_ClosePage); F(FPDFBitmap_CreateEx); F(FPDFBitmap_FillRect); F(FPDFBitmap_Destroy); F(FPDF_RenderPageBitmap);
    F(FPDF_CreateNewDocument); F(FPDF_ImportPagesByIndex); F(FPDFPage_GetRotation); F(FPDFPage_SetRotation);
    F(FPDF_GetPageWidthF); F(FPDF_GetPageHeightF); F(FPDF_DeviceToPage); F(FPDFPageObj_CreateNewPath); F(FPDFPath_MoveTo);
    F(FPDFPath_LineTo); F(FPDFPath_Close); F(FPDFPath_SetDrawMode); F(FPDFPageObj_SetFillColor); F(FPDFPageObj_SetStrokeColor);
    F(FPDFPageObj_SetStrokeWidth); F(FPDFPageObj_SetLineJoin); F(FPDFPageObj_SetLineCap); F(FPDFPageObj_SetBlendMode);
    F(FPDFText_LoadFont); F(FPDFText_LoadStandardFont); F(FPDFFont_Close); F(FPDFPageObj_CreateTextObj); F(FPDFText_SetText);
    F(FPDFPageObj_Transform); F(FPDFPage_InsertObject); F(FPDFPage_GenerateContent); F(FPDF_SaveAsCopy);
#undef F
    bool ok = false;
};
Api g_api;
// Used by the newer features only (document info, pictures -> PDF): loaded when present, never required.
struct ApiOpt {
#define F(name) decltype(&::name) name = nullptr
    F(FPDFText_LoadPage); F(FPDFText_ClosePage); F(FPDFText_CountChars); F(FPDFText_GetUnicode);
    F(FPDFText_GetCharBox); F(FPDF_PageToDevice); F(FPDF_GetDocPermissions);
    F(FPDF_GetSecurityHandlerRevision); F(FPDF_GetFormType); F(FPDFBookmark_GetFirstChild);
    F(FPDFCatalog_IsTagged); F(FPDFDoc_GetAttachmentCount); F(FPDFPage_GetAnnotCount); F(FPDFDoc_GetJavaScriptActionCount);
    F(FPDFPage_CountObjects); F(FPDFPage_GetObject); F(FPDFPageObj_GetType);
    F(FPDF_GetSignatureCount); F(FPDFPageObj_Destroy);
    F(FPDF_GetPageLabel); F(FPDF_GetMetaText); F(FPDFPage_New); F(FPDFPageObj_NewImageObj); F(FPDFImageObj_LoadJpegFileInline);
    F(FPDFImageObj_SetBitmap); F(FPDFImageObj_SetMatrix); F(FPDFPage_Flatten); F(FPDFPage_GetAnnot); F(FPDFPage_CloseAnnot); F(FPDFAnnot_GetSubtype);
    F(FPDFPage_CreateAnnot); F(FPDFAnnot_GetRect); F(FPDFAnnot_SetRect); F(FPDFAnnot_GetLink); F(FPDFAnnot_SetURI); F(FPDFLink_GetAction); F(FPDFAction_GetURIPath);
#undef F
    bool Forms() const { return FPDFPage_Flatten && FPDFPage_GetAnnot && FPDFPage_CloseAnnot && FPDFAnnot_GetSubtype; }
    bool Images() const { return FPDFPage_New && FPDFPageObj_NewImageObj && FPDFImageObj_LoadJpegFileInline && FPDFImageObj_SetBitmap && FPDFImageObj_SetMatrix; }
};
ApiOpt g_opt;

bool EnsureApi(std::wstring& err) {   // engine thread
    if (g_api.ok) return true;
    if (!docs::PdfEngineEnsure(err)) return false;
    HMODULE m = GetModuleHandleW(L"pdfium.dll");
    if (!m) { Log(L"edit.pdf: pdfium.dll isn't loaded"); err = L"the PDF engine didn't start"; return false; }
    bool all = true;
    auto get = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m, name));
        if (!fn) { all = false; Log(L"edit.pdf: pdfium export missing: %S", name); }
    };
#define G(name) get(g_api.name, #name)
    G(FPDF_LoadCustomDocument); G(FPDF_CloseDocument); G(FPDF_GetPageCount); G(FPDF_GetPageSizeByIndexF); G(FPDF_LoadPage);
    G(FPDF_ClosePage); G(FPDFBitmap_CreateEx); G(FPDFBitmap_FillRect); G(FPDFBitmap_Destroy); G(FPDF_RenderPageBitmap);
    G(FPDF_CreateNewDocument); G(FPDF_ImportPagesByIndex); G(FPDFPage_GetRotation); G(FPDFPage_SetRotation);
    G(FPDF_GetPageWidthF); G(FPDF_GetPageHeightF); G(FPDF_DeviceToPage); G(FPDFPageObj_CreateNewPath); G(FPDFPath_MoveTo);
    G(FPDFPath_LineTo); G(FPDFPath_Close); G(FPDFPath_SetDrawMode); G(FPDFPageObj_SetFillColor); G(FPDFPageObj_SetStrokeColor);
    G(FPDFPageObj_SetStrokeWidth); G(FPDFPageObj_SetLineJoin); G(FPDFPageObj_SetLineCap); G(FPDFPageObj_SetBlendMode);
    G(FPDFText_LoadFont); G(FPDFText_LoadStandardFont); G(FPDFFont_Close); G(FPDFPageObj_CreateTextObj); G(FPDFText_SetText);
    G(FPDFPageObj_Transform); G(FPDFPage_InsertObject); G(FPDFPage_GenerateContent); G(FPDF_SaveAsCopy);
#undef G
    if (!all) { err = L"this version of the PDF engine can't edit PDFs"; return false; }
    auto opt = [&](auto& fn, const char* name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m, name)); };
#define O(name) opt(g_opt.name, #name)
    O(FPDFText_LoadPage); O(FPDFText_ClosePage); O(FPDFText_CountChars); O(FPDFText_GetUnicode);
    O(FPDFText_GetCharBox); O(FPDF_PageToDevice); O(FPDF_GetDocPermissions);
    O(FPDF_GetSecurityHandlerRevision); O(FPDF_GetFormType); O(FPDFBookmark_GetFirstChild);
    O(FPDFCatalog_IsTagged); O(FPDFDoc_GetAttachmentCount); O(FPDFPage_GetAnnotCount); O(FPDFDoc_GetJavaScriptActionCount);
    O(FPDFPage_CountObjects); O(FPDFPage_GetObject); O(FPDFPageObj_GetType);
    O(FPDF_GetSignatureCount); O(FPDFPageObj_Destroy);
    O(FPDF_GetPageLabel); O(FPDF_GetMetaText); O(FPDFPage_New); O(FPDFPageObj_NewImageObj); O(FPDFImageObj_LoadJpegFileInline);
    O(FPDFImageObj_SetBitmap); O(FPDFImageObj_SetMatrix); O(FPDFPage_Flatten); O(FPDFPage_GetAnnot); O(FPDFPage_CloseAnnot); O(FPDFAnnot_GetSubtype);
    O(FPDFPage_CreateAnnot); O(FPDFAnnot_GetRect); O(FPDFAnnot_SetRect); O(FPDFAnnot_GetLink); O(FPDFAnnot_SetURI); O(FPDFLink_GetAction); O(FPDFAction_GetURIPath);
#undef O
    g_api.ok = true;
    return true;
}

// Run fn on the engine thread and wait (worker threads only - never the UI thread).
template <class F> void OnEngineAndWait(F fn) {
    std::mutex mx;
    std::condition_variable cv;
    bool done = false;
    docs::PdfEngineRun([&] {
        try { fn(); } catch (...) {}
        std::lock_guard<std::mutex> l(mx);
        done = true;
        cv.notify_one();
    }, false);
    std::unique_lock<std::mutex> l(mx);
    cv.wait(l, [&] { return done; });
}

int GetBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size) {
    OVERLAPPED ov{};
    ov.Offset = pos;
    DWORD got = 0;
    if (!ReadFile((HANDLE)param, buf, size, &got, &ov)) return 0;
    return got == size ? 1 : 0;
}

struct FileWriter : FPDF_FILEWRITE {
    HANDLE h = INVALID_HANDLE_VALUE;
    bool failed = false;
    FileWriter() { version = 1; WriteBlock = &FileWriter::Write; }
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;
    ~FileWriter() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Create(const std::wstring& path, bool rewrite) {
        // Hold one exclusive handle until the final xref is written. Closing and
        // reopening the staged PDF allowed other readers to block the rewrite.
        h = CreateFileW(path.c_str(), GENERIC_WRITE | (rewrite ? GENERIC_READ : 0), 0,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h != INVALID_HANDLE_VALUE;
    }
    static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
        auto* w = static_cast<FileWriter*>(self);
        DWORD n = 0;
        if (!WriteFile(w->h, data, size, &n, nullptr) || n != size) { w->failed = true; return 0; }
        return 1;
    }
};

// Cheap document checks on the PDF engine. Inspect individual annotations
// only on explicit review or replacement, never during initial page display.
enum PdfRisk : unsigned {
    Signatures = 1, Forms = 2, Bookmarks = 4, Tagged = 8, Attachments = 16,
    Encrypted = 32, Unchecked = 64, Annotations = 128, Scripts = 256, PageLabels = 512
};
unsigned DocumentRisks(FPDF_DOCUMENT d) {
    auto& a = g_opt;
    unsigned risk = 0;
    if (!a.FPDF_GetSignatureCount || !a.FPDF_GetFormType || !a.FPDFBookmark_GetFirstChild ||
        !a.FPDFCatalog_IsTagged || !a.FPDFDoc_GetAttachmentCount || !a.FPDF_GetSecurityHandlerRevision ||
        !a.FPDFDoc_GetJavaScriptActionCount || !a.FPDFPage_GetAnnotCount) risk |= Unchecked;
    if (a.FPDF_GetSignatureCount && a.FPDF_GetSignatureCount(d)!=0) risk |= Signatures;
    if (a.FPDF_GetFormType && a.FPDF_GetFormType(d)!=FORMTYPE_NONE) risk |= Forms;
    if (a.FPDFBookmark_GetFirstChild && a.FPDFBookmark_GetFirstChild(d,nullptr)) risk |= Bookmarks;
    if (a.FPDFCatalog_IsTagged && a.FPDFCatalog_IsTagged(d)) risk |= Tagged;
    if (a.FPDFDoc_GetAttachmentCount && a.FPDFDoc_GetAttachmentCount(d)!=0) risk |= Attachments;
    if (a.FPDFDoc_GetJavaScriptActionCount && a.FPDFDoc_GetJavaScriptActionCount(d)!=0) risk |= Scripts;
    if (a.FPDF_GetPageLabel && a.FPDF_GetPageLabel(d,0,nullptr,0)>2) risk |= PageLabels;   // the first page always has one if any has
    if (a.FPDF_GetSecurityHandlerRevision && a.FPDF_GetSecurityHandlerRevision(d)>=0) risk |= Encrypted;
    return risk;
}
std::wstring RiskLabels(unsigned flags) {
    std::wstring labels;
    for (auto [flag,label] : {std::pair{Signatures,L"digital signatures"},{Forms,L"form fields"},
            {Bookmarks,L"bookmarks"},{Tagged,L"accessibility tags"},{Attachments,L"attachments"},
            {Scripts,L"document actions"},{Encrypted,L"encryption"},{Annotations,L"annotations or links"},{PageLabels,L"page labels"},
            {Unchecked,L"features this PDF engine cannot check"}}) {
        if (flags & flag) { if (!labels.empty()) labels+=L", "; labels+=label; }
    }
    return labels;
}

// One loaded source document (engine thread owns doc + file handle).
struct Source {
    std::wstring path;
    LONGLONG written = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    FPDF_FILEACCESS access{};
    FPDF_DOCUMENT doc = nullptr;
    std::unique_ptr<EditSaveStage> picture;
    unsigned risks = 0;
};
struct Engine {   // shared between UI and engine thread; the fields are touched on the engine thread only
    std::vector<std::unique_ptr<Source>> sources;
    std::atomic<bool> closed{false};
    std::atomic<uint64_t> wanted{0};   // render generation
};

bool OpenSource(Engine& e, const std::wstring& path, int* index, std::vector<D2D1_SIZE_F>& sizes, std::wstring& err, Job* job = nullptr, bool temporary = false) {   // engine
    if (!EnsureApi(err)) return false;
    auto s = std::make_unique<Source>();
    s->path = path;
    s->file = CreateFileW(path.c_str(), GENERIC_READ, temporary ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                          FILE_FLAG_RANDOM_ACCESS | (temporary ? FILE_FLAG_DELETE_ON_CLOSE : 0), nullptr);
    LARGE_INTEGER sz{};
    if (s->file == INVALID_HANDLE_VALUE || !GetFileSizeEx(s->file, &sz) || sz.QuadPart <= 0 || sz.QuadPart >= 0xFFFFFFFFll) {
        if (s->file != INVALID_HANDLE_VALUE) CloseHandle(s->file);
        err = L"can't read the file";
        return false;
    }
    FILE_BASIC_INFO fileInfo{};
    if (GetFileInformationByHandleEx(s->file,FileBasicInfo,&fileInfo,sizeof fileInfo))
        s->written = fileInfo.LastWriteTime.QuadPart;
    s->access.m_FileLen = (unsigned long)sz.QuadPart;
    s->access.m_GetBlock = GetBlock;
    s->access.m_Param = s->file;
    s->doc = g_api.FPDF_LoadCustomDocument(&s->access, nullptr);
    if (!s->doc) { CloseHandle(s->file); err = L"not a PDF, damaged, or password-protected"; return false; }
    int n = g_api.FPDF_GetPageCount(s->doc);
    if (n <= 0 || (job && n > 10000)) {
        g_api.FPDF_CloseDocument(s->doc);
        CloseHandle(s->file);
        err = n > 10000 ? L"PDF packs support up to 10,000 pages per input" : L"this PDF has no readable pages";
        return false;
    }
    sizes.clear();
    for (int i = 0; i < n; ++i) {
        if (job && job->Cancelled()) {
            g_api.FPDF_CloseDocument(s->doc); CloseHandle(s->file); err = L"cancelled"; return false;
        }
        FS_SIZEF f{};
        if (!g_api.FPDF_GetPageSizeByIndexF(s->doc, i, &f) ||
            !std::isfinite(f.width) || !std::isfinite(f.height) || f.width <= 0 || f.height <= 0) f = {612, 792};
        sizes.push_back({f.width, f.height});
    }
    s->risks = DocumentRisks(s->doc);
    *index = (int)e.sources.size();
    e.sources.push_back(std::move(s));
    return true;
}

// ---------------------------------------------------------------------------------------------- model
enum class Kind { Text, Highlight, Ink, Rect, Line, Arrow, Cover };
struct Annot {
    uint32_t id = 0;
    Kind kind = Kind::Rect;
    std::vector<D2D1_POINT_2F> pts;   // display space (pt); text: top-left; rect kinds: two corners
    D2D1_COLOR_F color{1, 0, 0, 1};
    float width = 2.f, fontSize = 14.f;
    std::wstring text;
    float textWidth = 0;
    std::vector<size_t> breaks; // first point of each additional handwritten stroke
};
struct PageRef {
    uint32_t id = 0;
    int src = 0, index = 0;
    int rot = 0;              // extra clockwise quarter turns
    float w = 612, h = 792;   // source page size (its own /Rotate applied)
    std::vector<Annot> annots;
    float DW() const { return rot & 1 ? h : w; }
    float DH() const { return rot & 1 ? w : h; }
};
using Model = std::vector<PageRef>;

D2D1_RECT_F Bounds(const Annot& a, IDWriteFactory* dw = nullptr) {
    if (a.pts.empty()) return {};
    float l = a.pts[0].x, t = a.pts[0].y, r = l, b = t;
    for (auto& p : a.pts) { l = std::min(l, p.x); t = std::min(t, p.y); r = std::max(r, p.x); b = std::max(b, p.y); }
    if (a.kind == Kind::Text) {
        size_t lines = 1 + std::count(a.text.begin(), a.text.end(), L'\n');
        size_t longest = 0, cur = 0;
        for (wchar_t c : a.text) { if (c == L'\n') { longest = std::max(longest, cur); cur = 0; } else ++cur; }
        longest = std::max(longest, cur);
        r = l + std::max(20.f, a.textWidth > 0 ? a.textWidth : longest * a.fontSize * 0.55f);
        b = t + lines * a.fontSize * 1.2f;
    }
    float m = a.width / 2 + 2;
    (void)dw;
    return {l - m, t - m, r + m, b + m};
}

// Rotate display-space points with the page (one quarter turn clockwise; H = height before the turn).
void TurnCw(std::vector<Annot>& annots, float H) {
    for (auto& a : annots) for (auto& p : a.pts) p = {H - p.y, p.x};
}
void TurnCcw(std::vector<Annot>& annots, float W) {
    for (auto& a : annots) for (auto& p : a.pts) p = {p.y, W - p.x};
}

// ---------------------------------------------------------------------------------------------- saving (engine)
// ---------------------------------------------------------------------------------------------- document information
// PDFium reads the Info dictionary but can't write one, and every save here builds a new document (which PDFium gives
// "Creator / Producer: PDFium" and nothing else). So after PDFium has written the file, RewriteInfo rewrites it once:
// the objects are copied byte for byte (found through PDFium's classic xref table), the Info object is replaced or
// dropped, and a fresh xref table + trailer are written. Nothing of the old Info survives in the file.
struct PdfMeta {
    bool remove = false;   // no Info at all
    std::wstring title, author, subject, keywords, creator, producer, created;
};
PdfMeta ReadMeta(FPDF_DOCUMENT doc) {   // engine thread
    PdfMeta m;
    if (!g_opt.FPDF_GetMetaText || !doc) return m;
    auto get = [&](const char* tag) {
        unsigned long n = g_opt.FPDF_GetMetaText(doc, tag, nullptr, 0);   // bytes of UTF-16LE incl. the terminator
        if (n <= 2) return std::wstring();
        std::vector<unsigned short> b(n / 2 + 1, 0);
        g_opt.FPDF_GetMetaText(doc, tag, b.data(), n);
        return std::wstring(b.begin(), b.begin() + (n / 2 - 1));
    };
    m.title = get("Title"); m.author = get("Author"); m.subject = get("Subject"); m.keywords = get("Keywords");
    m.creator = get("Creator"); m.producer = get("Producer"); m.created = get("CreationDate");
    return m;
}
std::string PdfString(const std::wstring& s) {
    bool ascii = std::all_of(s.begin(), s.end(), [](wchar_t c) { return c >= 0x20 && c < 0x7F; });
    std::string r;
    if (ascii) {
        r = "(";
        for (wchar_t c : s) { if (c == L'(' || c == L')' || c == L'\\') r += '\\'; r += (char)c; }
        return r + ")";
    }
    r = "<FEFF";   // UTF-16BE with a byte order mark
    char h[8];
    for (wchar_t c : s) { snprintf(h, sizeof h, "%04X", (unsigned)c); r += h; }
    return r + ">";
}
// Only examine the object dictionary in PDFium's freshly written, classic-xref
// output. Never search compressed bytes, strings or nested dictionaries for a
// tag: an image or a drawing stream can contain the same literal characters.
bool IsMetadataStream(std::string_view obj) {
    size_t i = 0;
    auto token = [&]() -> std::string_view {
        while (i < obj.size()) {
            if (isspace((unsigned char)obj[i])) { ++i; continue; }
            if (obj[i] != '%') break;
            while (i < obj.size() && obj[i] != '\r' && obj[i] != '\n') ++i;
        }
        if (i == obj.size()) return {};
        const size_t start = i;
        const char c = obj[i++];
        if ((c == '<' || c == '>') && i < obj.size() && obj[i] == c) ++i;
        else if (c == '<') {
            while (i < obj.size() && obj[i++] != '>') {}
        } else if (c == '(') {
            size_t depth = 1;
            while (i < obj.size() && depth) {
                char ch = obj[i++];
                if (ch == '\\' && i < obj.size()) ++i;
                else if (ch == '(') ++depth;
                else if (ch == ')') --depth;
            }
        } else if (c != '[' && c != ']') {
            while (i < obj.size() && !isspace((unsigned char)obj[i]) &&
                   std::string_view("()<>[]{}/%").find(obj[i]) == std::string_view::npos) ++i;
        }
        return obj.substr(start, i - start);
    };
    token(); token();
    if (token() != "obj" || token() != "<<") return false;
    int depth = 1;
    std::string_view previous;
    bool metadata = false, xml = false;
    while (depth) {
        auto t = token();
        if (t.empty()) return false;
        if (t == "<<" || t == "[") ++depth;
        else if (t == ">>" || t == "]") --depth;
        else if (depth == 1) {
            if (previous == "/Type" && t == "/Metadata") metadata = true;
            if (previous == "/Subtype" && t == "/XML") xml = true;
        }
        previous = t;
    }
    return metadata && xml && token() == "stream";
}

bool RewriteInfo(FileWriter& writer, const PdfMeta& meta, std::wstring& err) {
    std::string b;
    {
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(writer.h, &sz) || sz.QuadPart > 0x7FFFFFFF ||
            !SetFilePointerEx(writer.h, {}, nullptr, FILE_BEGIN)) {
            err = L"can't read the written PDF";
            return false;
        }
        b.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        if (!ReadFile(writer.h, b.data(), (DWORD)b.size(), &got, nullptr) || got != b.size()) {
            err = L"can't read the written PDF";
            return false;
        }
    }
    auto fail = [&] { err = L"couldn't write the document information"; return false; };
    size_t sx = b.rfind("startxref");
    if (sx == std::string::npos) return fail();
    size_t xo = (size_t)strtoull(b.c_str() + sx + 9, nullptr, 10);
    if (xo >= b.size() || b.compare(xo, 4, "xref") != 0) return fail();   // (an xref stream: not what PDFium writes)
    size_t p = xo + 4;
    auto ws = [&] { while (p < b.size() && isspace((unsigned char)b[p])) ++p; };
    std::map<int, std::pair<uint64_t, int>> used;   // object -> (offset, generation)
    int size = 0;
    for (;;) {
        ws();
        if (p >= b.size()) return fail();
        if (b.compare(p, 7, "trailer") == 0) break;
        char* e = nullptr;
        long start = strtol(b.c_str() + p, &e, 10);
        if (e == b.c_str() + p) return fail();
        p = e - b.c_str();
        long count = strtol(b.c_str() + p, &e, 10);
        p = e - b.c_str();
        for (long k = 0; k < count; ++k) {
            ws();
            uint64_t off = strtoull(b.c_str() + p, &e, 10);
            p = e - b.c_str();
            ws();
            long gen = strtol(b.c_str() + p, &e, 10);
            p = e - b.c_str();
            ws();
            if (p >= b.size()) return fail();
            char t = b[p++];
            if (t == 'n' && start + k > 0) { if (off >= xo) return fail(); used[(int)(start + k)] = {off, (int)gen}; }
        }
        size = std::max(size, (int)(start + count));
    }
    size_t tEnd = b.find("startxref", p);
    std::string tr = b.substr(p, tEnd - p);
    auto ref = [&](const char* key, int& num, int& gen) {
        size_t k = tr.find(key);
        return k != std::string::npos && sscanf_s(tr.c_str() + k + strlen(key), " %d %d R", &num, &gen) == 2;
    };
    int rootN = 0, rootG = 0, infoN = 0, infoG = 0;
    if (!ref("/Root", rootN, rootG)) return fail();
    ref("/Info", infoN, infoG);
    std::string id;
    if (size_t k = tr.find("/ID"); k != std::string::npos) {
        size_t e = tr.find(']', k);
        if (e != std::string::npos) id = tr.substr(k, e - k + 1);
    }
    std::vector<std::pair<uint64_t, int>> order;
    for (auto& [n, og] : used) order.push_back({og.first, n});
    std::sort(order.begin(), order.end());
    std::string out = b.substr(0, order.empty() ? xo : (size_t)order[0].first);
    std::map<int, std::pair<uint64_t, int>> nu;
    for (size_t i = 0; i < order.size(); ++i) {
        auto [off, n] = order[i];
        uint64_t end = i + 1 < order.size() ? order[i + 1].first : xo;
        if (n == infoN) continue;
        nu[n] = {out.size(), used[n].second};
        if (end <= off || end > b.size()) return fail();
        if (meta.remove && IsMetadataStream(std::string_view(b).substr((size_t)off, (size_t)(end - off)))) {
            // Imported pages can retain XMP independently of trailer Info.
            // Keep references valid, but discard the old dictionary and payload.
            constexpr std::string_view empty = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"/></x:xmpmeta>";
            out += std::to_string(n) + " " + std::to_string(used[n].second) +
                   " obj\n<</Type/Metadata/Subtype/XML/Length " + std::to_string(empty.size()) + ">>\nstream\n";
            out.append(empty);
            out += "\nendstream\nendobj\n";
            continue;
        }
        out.append(b, (size_t)off, (size_t)(end - off));
    }
    std::string fields;
    if (!meta.remove) {
        auto add = [&](const char* key, const std::wstring& v) { if (!v.empty()) fields += std::string("/") + key + " " + PdfString(v); };
        add("Title", meta.title); add("Author", meta.author); add("Subject", meta.subject); add("Keywords", meta.keywords);
        add("Creator", meta.creator); add("Producer", meta.producer); add("CreationDate", meta.created);
    }
    int newInfo = 0;
    if (!fields.empty()) {
        newInfo = infoN > 0 ? infoN : size;
        size = std::max(size, newInfo + 1);
        if (!out.empty() && out.back() != '\n') out += "\n";
        nu[newInfo] = {out.size(), 0};
        out += std::to_string(newInfo) + " 0 obj\n<<" + fields + ">>\nendobj\n";
    }
    uint64_t xref = out.size();
    out += "xref\n0 " + std::to_string(size) + "\n0000000000 65535 f\r\n";
    char line[40];
    for (int n = 1; n < size; ++n) {
        auto it = nu.find(n);
        if (it != nu.end()) snprintf(line, sizeof line, "%010llu %05d n\r\n", (unsigned long long)it->second.first, it->second.second);
        else snprintf(line, sizeof line, "0000000000 00000 f\r\n");
        out += line;
    }
    out += "trailer\n<</Size " + std::to_string(size) + "/Root " + std::to_string(rootN) + " " + std::to_string(rootG) + " R";
    if (newInfo) out += "/Info " + std::to_string(newInfo) + " 0 R";
    out += id + ">>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    if (!SetFilePointerEx(writer.h, {}, nullptr, FILE_BEGIN)) return fail();
    for (size_t pos = 0; pos < out.size();) {
        DWORD n = (DWORD)std::min<size_t>(out.size() - pos, 16u << 20);
        if (!FileWriter::Write(&writer, out.data() + pos, n)) return fail();
        pos += n;
    }
    // Removing metadata can shorten the output. Never leave the old trailer behind.
    if (!SetEndOfFile(writer.h)) return fail();
    return true;
}

// PDFium embeds one font for typed fields. DirectWrite's canvas fallback can
// show glyphs that are absent from the file we actually embed. Check its exact
// face on the engine worker and refuse a clipped or incomplete field.
bool CheckFieldFont(const Model& pages, const std::wstring& path, Job& job, std::wstring& err) {
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteFontFile> file;
    ComPtr<IDWriteFontFace> face;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),
                                    reinterpret_cast<IUnknown**>(dw.GetAddressOf()))) ||
        FAILED(dw->CreateFontFileReference(path.c_str(),nullptr,&file)) ||
        FAILED(dw->CreateFontFace(DWRITE_FONT_FACE_TYPE_TRUETYPE,1,file.GetAddressOf(),0,
                                  DWRITE_FONT_SIMULATIONS_NONE,&face))) {
        err = L"Couldn't verify the PDF text font. Check that Arial is installed.";
        return false;
    }
    DWRITE_FONT_METRICS metrics{};
    face->GetMetrics(&metrics);
    for (size_t i=0; i<pages.size(); ++i) {
        if (job.Cancelled()) return false;
        const auto& page = pages[i];
        for (const auto& a : page.annots) {
            if (a.kind!=Kind::Text || a.text.empty() || a.pts.empty()) continue;
            std::vector<UINT32> chars(a.text.begin(),a.text.end());
            for (auto& c : chars) if (c == '\n') c = ' ';
            std::vector<UINT16> glyphs(chars.size());
            std::vector<DWRITE_GLYPH_METRICS> advances(chars.size());
            if (FAILED(face->GetGlyphIndices(chars.data(),UINT32(chars.size()),glyphs.data())) ||
                std::find(glyphs.begin(),glyphs.end(),0) != glyphs.end() ||
                FAILED(face->GetDesignGlyphMetrics(glyphs.data(),UINT32(glyphs.size()),advances.data()))) {
                err = Format(L"Page %zu has text Arial can't print. Change the unsupported characters.",i+1);
                return false;
            }
            double line=0, longest=0;
            int rows=1;
            for (size_t k=0; k<chars.size(); ++k) {
                if (a.text[k] == '\n') { line=0; ++rows; continue; }
                line += double(advances[k].advanceWidth)*a.fontSize/metrics.designUnitsPerEm;
                longest = std::max(longest,line);
            }
            if (a.pts[0].x < 0 || a.pts[0].y < 0 || a.pts[0].x+longest > page.DW()+.5 ||
                a.pts[0].y+rows*1.2*a.fontSize > page.DH()+.5) {
                err = Format(L"Text runs off page %zu. Move the field, reduce its size or start a new line.",i+1);
                return false;
            }
        }
    }
    return true;
}

bool HasFields(FPDF_PAGE page) {
    if (!g_opt.FPDFPage_GetAnnotCount || !g_opt.Forms()) return true;
    bool found = false;
    for (int i = 0, n = g_opt.FPDFPage_GetAnnotCount(page); i < n && !found; ++i)
        if (FPDF_ANNOTATION note = g_opt.FPDFPage_GetAnnot(page, i)) { found = g_opt.FPDFAnnot_GetSubtype(note) == FPDF_ANNOT_WIDGET; g_opt.FPDFPage_CloseAnnot(note); }
    return found;
}

// Draws the fields of a page into it. That takes every annotation off the page, so its web links are put back.
bool DrawFields(FPDF_DOCUMENT doc, FPDF_PAGE page) {
    if (!g_opt.Forms()) return false;
    struct Link { FS_RECTF box; std::string uri; };
    std::vector<Link> links;
    const bool canLink = g_opt.FPDFPage_CreateAnnot && g_opt.FPDFAnnot_GetRect && g_opt.FPDFAnnot_SetRect && g_opt.FPDFAnnot_GetLink &&
                         g_opt.FPDFAnnot_SetURI && g_opt.FPDFLink_GetAction && g_opt.FPDFAction_GetURIPath;
    for (int i = 0, n = canLink ? g_opt.FPDFPage_GetAnnotCount(page) : 0; i < n; ++i) {
        FPDF_ANNOTATION note = g_opt.FPDFPage_GetAnnot(page, i);
        if (!note) continue;
        Link link{};
        FPDF_LINK from = g_opt.FPDFAnnot_GetSubtype(note) == FPDF_ANNOT_LINK ? g_opt.FPDFAnnot_GetLink(note) : nullptr;
        FPDF_ACTION action = from ? g_opt.FPDFLink_GetAction(from) : nullptr;
        const unsigned long size = action ? g_opt.FPDFAction_GetURIPath(doc, action, nullptr, 0) : 0;
        if (size > 1 && size < 65536 && g_opt.FPDFAnnot_GetRect(note, &link.box)) {
            link.uri.resize(size);
            g_opt.FPDFAction_GetURIPath(doc, action, link.uri.data(), size);
            link.uri.resize(strlen(link.uri.c_str()));
            links.push_back(std::move(link));
        }
        g_opt.FPDFPage_CloseAnnot(note);
    }
    if (g_opt.FPDFPage_Flatten(page, FLAT_NORMALDISPLAY) == FLATTEN_FAIL) return false;
    for (const Link& link : links)
        if (FPDF_ANNOTATION note = g_opt.FPDFPage_CreateAnnot(page, FPDF_ANNOT_LINK)) {
            g_opt.FPDFAnnot_SetRect(note, &link.box);
            g_opt.FPDFAnnot_SetURI(note, link.uri.c_str());
            g_opt.FPDFPage_CloseAnnot(note);
        }
    return true;
}

bool BuildAndSave(Engine& e, const Model& m, const std::wstring& out, std::wstring& err, Job& job,
                  const PdfMeta* meta = nullptr, float progressStart = 0, float progressSpan = 1) {
    if (!EnsureApi(err)) return false;
    auto& A = g_api;
    FPDF_DOCUMENT doc = A.FPDF_CreateNewDocument();
    if (!doc) { err = L"couldn't create the document"; return false; }
    // Keep the verified font bytes alive for the entire export.
    FPDF_FONT font = nullptr;
    std::string fontData;
    bool needFont = false;
    for (auto& p : m) for (auto& a : p.annots) needFont |= a.kind == Kind::Text && !a.text.empty();
    if (needFont) {
        wchar_t win[MAX_PATH];
        GetWindowsDirectoryW(win, MAX_PATH);
        std::wstring fontPath = std::wstring(win) + L"\\Fonts\\arial.ttf";
        if (!CheckFieldFont(m,fontPath,job,err)) { A.FPDF_CloseDocument(doc); return false; }
        HANDLE f = CreateFileW(fontPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            GetFileSizeEx(f, &sz);
            fontData.resize((size_t)sz.QuadPart);
            DWORD got = 0;
            if (!ReadFile(f, fontData.data(), (DWORD)fontData.size(), &got, nullptr) || got != fontData.size()) fontData.clear();
            CloseHandle(f);
        }
    }
    if (needFont) {
        if (!fontData.empty()) font = A.FPDFText_LoadFont(doc, (const uint8_t*)fontData.data(), (uint32_t)fontData.size(), FPDF_FONT_TRUETYPE, 1);
        if (!font) { err = L"Couldn't embed Arial for PDF text."; A.FPDF_CloseDocument(doc); return false; }
    }
    bool ok = true;
    // A page copy takes the fields of a form along but neither their answers nor the document's list of fields: other readers
    // would show an answered form empty. So the answers are drawn into the copied pages, as printing does.
    for (size_t i = 0; i < m.size() && g_opt.Forms(); ++i) {   // an answer without a picture of its own gets one when it is first drawn
        if (job.Cancelled() || m[i].src < 0 || m[i].src >= (int)e.sources.size() || !(e.sources[m[i].src]->risks & Forms)) continue;
        if (FPDF_PAGE pg = A.FPDF_LoadPage(e.sources[m[i].src]->doc, m[i].index)) {
            uint32_t px[16]{};
            if (HasFields(pg)) if (auto bmp = A.FPDFBitmap_CreateEx(4, 4, FPDFBitmap_BGRx, px, 16)) {
                A.FPDF_RenderPageBitmap(bmp, pg, 0, 0, 4, 4, 0, FPDF_ANNOT);
                A.FPDFBitmap_Destroy(bmp);
            }
            A.FPDF_ClosePage(pg);
        }
    }
    // Copy pages in runs from the same source: one import call shares fonts / images between its pages
    // (page-by-page imports would duplicate them and bloat the file).
    for (size_t i = 0; i < m.size() && ok;) {
        if (job.Cancelled()) { ok = false; err = L"cancelled"; break; }
        if (m[i].src < 0 || m[i].src >= (int)e.sources.size()) { ok = false; err = L"missing source"; break; }
        std::vector<int> idx;
        size_t j = i;
        while (j < m.size() && m[j].src == m[i].src) idx.push_back(m[j++].index);
        if (!A.FPDF_ImportPagesByIndex(doc, e.sources[m[i].src]->doc, idx.data(), (unsigned long)idx.size(), (int)i)) {
            ok = false;
            err = Format(L"couldn't copy pages %zu-%zu", i + 1, j);
        }
        i = j;
        job.Progress(progressStart + progressSpan * (0.3f * i / m.size()));
    }
    for (size_t i = 0; i < m.size() && ok; ++i) {
        if (job.Cancelled()) { ok = false; err = L"cancelled"; break; }
        const PageRef& pr = m[i];
        if (e.sources[pr.src]->risks & Forms) {
            FPDF_PAGE form = A.FPDF_LoadPage(doc, (int)i);
            const bool fields = form && HasFields(form);
            const bool drawn = !fields || DrawFields(doc, form);
            if (form) A.FPDF_ClosePage(form);
            if (!drawn) { ok = false; err = Format(L"Couldn't keep the form answers on page %zu.", i + 1); break; }
        }
        if (pr.rot == 0 && pr.annots.empty()) continue;   // copied as is
        FPDF_PAGE pg = A.FPDF_LoadPage(doc, (int)i);
        if (!pg) { ok = false; err = L"couldn't load a copied page"; break; }
        A.FPDFPage_SetRotation(pg, (A.FPDFPage_GetRotation(pg) + pr.rot) % 4);
        if (!pr.annots.empty()) {
            float W = A.FPDF_GetPageWidthF(pg), H = A.FPDF_GetPageHeightF(pg);
            const int K = 20;
            int sx = std::max(1, int(W * K + .5f)), sy = std::max(1, int(H * K + .5f));
            // display point -> PDF user space (rotation handled by PDFium)
            auto map = [&](D2D1_POINT_2F p, double* ux, double* uy) {
                A.FPDF_DeviceToPage(pg, 0, 0, sx, sy, 0, int(std::lround(p.x * K)), int(std::lround(p.y * K)), ux, uy);
            };
            auto color = [](const D2D1_COLOR_F& c, float a) {
                return std::array<unsigned, 4>{unsigned(c.r * 255 + .5f), unsigned(c.g * 255 + .5f), unsigned(c.b * 255 + .5f), unsigned(a * 255 + .5f)};
            };
            auto polygon = [&](const std::vector<D2D1_POINT_2F>& pts, bool close, const std::vector<size_t>* breaks = nullptr) {
                FPDF_PAGEOBJECT path = nullptr;
                for (size_t k = 0; k < pts.size(); ++k) {
                    double x, y;
                    map(pts[k], &x, &y);
                    if (!k) path = A.FPDFPageObj_CreateNewPath((float)x, (float)y);
                    else if (breaks && std::binary_search(breaks->begin(),breaks->end(),k))
                        A.FPDFPath_MoveTo(path,(float)x,(float)y);
                    else A.FPDFPath_LineTo(path, (float)x, (float)y);
                    if (!path) break;
                }
                if (path && close) A.FPDFPath_Close(path);
                return path;
            };
            for (auto& a : pr.annots) {
                if (a.pts.empty()) continue;
                auto c = color(a.color, 1.f);
                if (a.kind == Kind::Text) {
                    if (a.text.empty()) continue;
                    if (!font) { ok = false; err = L"Couldn't load the font for this field."; break; }
                    // one text object per line, upright in the page as displayed
                    double ox, oy, xx, xy, ux, uy;
                    size_t start = 0;
                    for (int line = 0;; ++line) {
                        size_t e2 = a.text.find(L'\n', start);
                        std::wstring s = a.text.substr(start, e2 == std::wstring::npos ? std::wstring::npos : e2 - start);
                        D2D1_POINT_2F base{a.pts[0].x, a.pts[0].y + a.fontSize * (0.92f + 1.2f * line)};
                        map(base, &ox, &oy);
                        map({base.x + 100, base.y}, &xx, &xy);
                        map({base.x, base.y - 100}, &ux, &uy);
                        double dx = (xx - ox) / 100, dy = (xy - oy) / 100, vx = (ux - ox) / 100, vy = (uy - oy) / 100;
                        if (!s.empty()) {
                            FPDF_PAGEOBJECT t = A.FPDFPageObj_CreateTextObj(doc, font, a.fontSize);
                            std::u16string u(s.begin(), s.end());
                            if (!t || !A.FPDFText_SetText(t,reinterpret_cast<FPDF_WIDESTRING>(u.c_str()))) {
                                if (t && g_opt.FPDFPageObj_Destroy) g_opt.FPDFPageObj_Destroy(t);
                                ok = false;
                                err = Format(L"Couldn't write a field on page %zu.",i+1);
                                break;
                            }
                            {
                                A.FPDFPageObj_SetFillColor(t, c[0], c[1], c[2], 255);
                                A.FPDFPageObj_Transform(t, dx, dy, vx, vy, ox, oy);
                                A.FPDFPage_InsertObject(pg, t);
                            }
                        }
                        if (e2 == std::wstring::npos) break;
                        start = e2 + 1;
                    }
                    continue;
                }
                std::vector<D2D1_POINT_2F> pts = a.pts;
                bool rectKind = a.kind == Kind::Rect || a.kind == Kind::Highlight || a.kind == Kind::Cover;
                if (rectKind && pts.size() >= 2) {
                    D2D1_POINT_2F p0 = pts[0], p1 = pts.back();
                    pts = {{p0.x, p0.y}, {p1.x, p0.y}, {p1.x, p1.y}, {p0.x, p1.y}};
                }
                FPDF_PAGEOBJECT path = polygon(pts, rectKind, &a.breaks);
                if (!path) { ok = false; err = L"Couldn't write the markup."; break; }
                switch (a.kind) {
                case Kind::Highlight:
                    A.FPDFPageObj_SetFillColor(path, c[0], c[1], c[2], 110);
                    A.FPDFPageObj_SetBlendMode(path, "Multiply");
                    A.FPDFPath_SetDrawMode(path, FPDF_FILLMODE_WINDING, 0);
                    break;
                case Kind::Cover:
                    A.FPDFPageObj_SetFillColor(path, c[0], c[1], c[2], 255);
                    A.FPDFPath_SetDrawMode(path, FPDF_FILLMODE_WINDING, 0);
                    break;
                default:
                    A.FPDFPageObj_SetStrokeColor(path, c[0], c[1], c[2], 255);
                    A.FPDFPageObj_SetStrokeWidth(path, a.width);
                    A.FPDFPageObj_SetLineCap(path, FPDF_LINECAP_ROUND);
                    A.FPDFPageObj_SetLineJoin(path, FPDF_LINEJOIN_ROUND);
                    A.FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                }
                A.FPDFPage_InsertObject(pg, path);
                if (a.kind == Kind::Arrow && a.pts.size() >= 2) {   // filled head
                    D2D1_POINT_2F p0 = a.pts.front(), p1 = a.pts.back();
                    float dx = p1.x - p0.x, dy = p1.y - p0.y, len = std::max(0.001f, std::sqrt(dx * dx + dy * dy));
                    float ux = dx / len, uy = dy / len, hl = std::max(8.f, a.width * 4), hw = hl * 0.55f;
                    std::vector<D2D1_POINT_2F> head = {p1, {p1.x - ux * hl + uy * hw, p1.y - uy * hl - ux * hw}, {p1.x - ux * hl - uy * hw, p1.y - uy * hl + ux * hw}};
                    if (FPDF_PAGEOBJECT h2 = polygon(head, true)) {
                        A.FPDFPageObj_SetFillColor(h2, c[0], c[1], c[2], 255);
                        A.FPDFPath_SetDrawMode(h2, FPDF_FILLMODE_WINDING, 0);
                        A.FPDFPage_InsertObject(pg, h2);
                    }
                }
            }
            if (ok && !A.FPDFPage_GenerateContent(pg)) { ok = false; err = L"couldn't write the page content"; }
        }
        A.FPDF_ClosePage(pg);
        job.Progress(progressStart + progressSpan * (0.3f + 0.5f * (i + 1) / m.size()));
    }
    if (ok) {
        FileWriter w;
        if (!w.Create(out, meta != nullptr)) { ok = false; err = L"can't create the output file"; }
        else {
            ok = A.FPDF_SaveAsCopy(doc, &w, FPDF_NO_INCREMENTAL) && !w.failed;
            if (!ok) err = L"PDFium couldn't write the document";
            if (ok && meta) ok = RewriteInfo(w, *meta, err);
        }
    }
    if (font) A.FPDFFont_Close(font);
    A.FPDF_CloseDocument(doc);
    return ok;
}

// ---------------------------------------------------------------------------------------------- split (editor + quick action)
bool SplitParts(int pages, const PdfSplitSpec& s, std::vector<std::pair<int, int>>& parts, std::wstring& err) {
    parts.clear();
    if (!s.ranges.empty()) return ParsePageRanges(s.ranges, pages, parts, err);
    int n = std::max(1, s.every);
    for (int a = 1; a <= pages; a += n) parts.push_back({a, std::min(pages, a + n - 1)});
    if (parts.empty()) { err = L"the PDF has no pages"; return false; }
    return true;
}
// "<outDir>\<stem> (pages 1-3).<ext>" that doesn't exist yet (outDir empty = the input's folder).
// (Taken names get " (2)", " (3)" after the part: "report (page 4) (2).pdf" - QuickOutputPath's "(page 4 2)" would
// read as another page.)
std::wstring PartPath(const std::wstring& in, const std::wstring& outDir, const std::wstring& what, const std::wstring& ext) {
    std::wstring name = NameOf(in);
    size_t dot = name.find_last_of(L'.');
    std::wstring base = (outDir.empty() ? DirOf(in) : outDir) + L"\\" + (dot == std::wstring::npos ? name : name.substr(0, dot)) +
                        L" (" + what + L")";
    for (int k = 1; k < 1000; ++k) {
        std::wstring p = base + (k > 1 ? Format(L" (%d)", k) : L"") + L"." + ext;
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
    return base + L"." + ext;
}
std::wstring PagesWhat(int a, int b) { return a == b ? Format(L"page %d", a) : Format(L"pages %d-%d", a, b); }

// Headless actions retain their all-or-nothing contract. Keep handles to
// just-created files until the whole group succeeds. A failed action can
// then roll back its own output without deleting anything by a public name.
struct QuickPdfBatch {
    std::vector<HANDLE> pending;
    bool complete = false;
    ~QuickPdfBatch() {
        for (HANDLE h : pending) {
            if (!complete) {
                FILE_DISPOSITION_INFO remove{TRUE};
                SetFileInformationByHandle(h,FileDispositionInfo,&remove,sizeof remove);
            }
            CloseHandle(h);
        }
    }
    bool Add(const EditSaveStage& stage, const std::wstring& out, Job& job, std::wstring& err) {
        if (job.Cancelled()) { err=L"cancelled"; return false; }
        DWORD n = GetFullPathNameW(out.c_str(),0,nullptr,nullptr);
        if (!n || n > 32768) { err=L"Check the output path."; return false; }
        std::wstring path(n,L'\0');
        DWORD len = GetFullPathNameW(out.c_str(),n,path.data(),nullptr);
        if (!len || len >= n) { err=L"Check the output path."; return false; }
        std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + len*sizeof(wchar_t));
        auto* dest = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
        dest->FileNameLength = len*sizeof(wchar_t);
        memcpy(dest->FileName,path.data(),dest->FileNameLength);
        HANDLE h = CreateFileW(stage.File().c_str(),DELETE | FILE_READ_ATTRIBUTES,FILE_SHARE_READ,
                               nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (h == INVALID_HANDLE_VALUE) { err=L"Cannot open the staged output."; return false; }
        if (!SetFileInformationByHandle(h,FileRenameInfo,dest,DWORD(buf.size()))) {
            CloseHandle(h);
            err=L"Couldn't write "+NameOf(out);
            return false;
        }
        pending.push_back(h);
        return true;
    }
};

bool WriteParts(Engine& e, const Model& m, const std::vector<std::pair<int, int>>& parts, const std::wstring& in,
                const std::wstring& outDir, const PdfMeta& meta, std::vector<std::wstring>& outs, Job& job, std::wstring& err) {
    outs.clear();
    QuickPdfBatch batch;
    batch.pending.reserve(parts.size());
    bool ok = true;
    for (size_t i = 0; i < parts.size() && ok; ++i) {
        if (job.Cancelled()) { ok = false; err = L"cancelled"; break; }
        auto [a, b] = parts[i];
        Model sub(m.begin() + (a - 1), m.begin() + b);
        std::wstring out = PartPath(in, outDir, PagesWhat(a, b), L"pdf");
        EditSaveStage stage;
        if (DWORD error = stage.Create(out)) { ok=false; err=SysErrorText(error); break; }
        job.Progress(float(i) / parts.size(), Format(L"Writing %s (%zu of %zu)", PagesWhat(a, b).c_str(), i + 1, parts.size()));
        OnEngineAndWait([&] { ok = BuildAndSave(e, sub, stage.File(), err, job, &meta,
                                            float(i)/parts.size(), 1.f/parts.size()); });
        if (ok) ok = batch.Add(stage,out,job,err);
        if (ok) outs.push_back(out);
    }
    batch.complete = ok;
    if (!ok) outs.clear();
    return ok;
}

// ---------------------------------------------------------------------------------------------- editor
// Engine-thread callbacks reach the window only through this (OnClose clears `win` under the lock).
struct Pending { std::wstring key; UINT w, h; std::shared_ptr<std::vector<uint8_t>> px; };
struct Bridge {
    std::mutex mx;
    EditorWindow* win = nullptr;
    std::vector<Pending> pending;
    void Post(std::function<void()> fn) { std::lock_guard<std::mutex> l(mx); if (win) win->Post(std::move(fn)); }
};

enum ToolId { kSelect = 1, kText, kHighlight, kInk, kRect, kLine, kArrow, kCover };
constexpr float kSideW = 168.f, kThumbW = 112.f, kThumbGap = 30.f;

int MemBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size);

class PdfEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Document; }

    bool OnOpen(std::wstring& err) override {
        (void)err;
        eng_ = std::make_shared<Engine>();
        bridge_ = std::make_shared<Bridge>();
        bridge_->win = this;
        auto eng = eng_;
        auto br = bridge_;
        std::wstring path = Path();
        double t0 = NowMs();
        // load on the engine thread, come back on the UI thread (Post is dropped if the window is gone)
        docs::PdfEngineRun([this, eng, br, path, t0] {
            int idx = -1;
            std::vector<D2D1_SIZE_F> sizes;
            std::wstring e;
            bool ok = OpenSource(*eng, path, &idx, sizes, e);
            PdfMeta meta = ok ? ReadMeta(eng->sources[idx]->doc) : PdfMeta{};
            unsigned risk = ok ? eng->sources[idx]->risks : 0;
            br->Post([this, ok, idx, sizes, e, t0, meta, risk] {
                originalPages_ = int(sizes.size());
                originalRisks_ = risk;
                if (risk & Encrypted) workspace_ = FindPages;
                signatureRisk_ = (risk & (Signatures|Unchecked)) != 0;
                if (!ok) { OpenFailed(e); failed_ = true; ContentReady(); return; }
                meta_ = meta;
                for (size_t i = 0; i < sizes.size(); ++i) model_.push_back({nextId_++, idx, (int)i, 0, sizes[i].width, sizes[i].height, {}});
                sel_ = {0};
                current_ = 0;
                loaded_ = true;
                AcceptFileDrops();
                Log(L"edit.pdf: %s %zu pages, %.1f ms", FileName().c_str(), model_.size(), NowMs() - t0);
                SetTool(kSelect);
                RebuildPanel();
                ContentReady();
                Invalidate();
            });
        }, false);
        return true;
    }

    std::vector<Tool> Tools() override {
        return {{kSelect, 0xE8B0, L"Select / move", L"edit.tool_select"},
                {kText, 0xE8D2, L"Text box", L"edit.tool_text", true},
                {kHighlight, ui::Icon::Highlight, L"Highlight", L"edit.tool_highlight"},
                {kInk, ui::Icon::Pen, L"Freehand ink", L"edit.tool_pen"},
                {kRect, 0xE739, L"Rectangle", L"edit.tool_rect"},
                {kLine, 0xE738, L"Line", nullptr},
                {kArrow, 0xE72A, L"Arrow", L"edit.tool_arrow"},
                {kCover, 0xE7B3, L"Cover box", L"edit.tool_redact", true}};
    }
    const wchar_t* SaveBlockedReason() const override {
        if (scanProof_) return L"Use Save smaller copy or return to pages.";
        return originalRisks_ & Encrypted ? L"Use the original viewer to keep PDF encryption." : nullptr;
    }
    void OnHistoryChanged() override { ClearScan(); review_.reset(); ResetOutputs(); }
    void OnToolChanged(int, int tool) override {
        ClearScan();
        if (tool != kSelect && SaveBlockedReason()) { SetTool(kSelect); Note(SaveBlockedReason(),true); return; }
        if (tool != kSelect) { ResetFind(); review_.reset(); }
        EndFill();
        FinishText();
        if (tool != kSelect) { PickOnly(); overview_ = false; workspace_ = Mark; }
        RebuildPanel(); Invalidate();
    }

    bool CanDragSavedFile() const override { return !Dirty() && !textEdit_; }
    std::wstring PanelTitle() override {
        return loaded_ ? Format(L"Page %d of %zu",current_+1,model_.size()) : L"PDF";
    }

    void BuildPanel(Panel& p) override {
        if (!loaded_) return;
        int nsel = (int)sel_.size();
        if (originalRisks_ & Encrypted) p.Label(L"Read only. Use the original viewer to keep PDF encryption.");
        else if (originalRisks_) p.Label(L"New copy only. Rebuilding can change or remove "+RiskLabels(originalRisks_)+L". Keep the original.");
        if (!(originalRisks_ & Encrypted) && originalRisks_ & Forms) p.Label(L"Answers in form fields become part of the page. The copy can't be filled in again.");
        if (scanProof_) { ScanPanel(p); return; }
        WorkspacePanel(p);
        if (CurrentTool() == kCover || HasCover(model_))
            if (HasCover(model_)) RedactPanel(p);
            else p.Label(L"Visual cover only. Text underneath can still be searched and copied. This is not secure redaction.", false);
        if (workspace_ == FindPages || (originalRisks_ & Encrypted)) return;
        if (workspace_ == Organize || workspace_ == ExportPages) {
            if (workspace_ == ExportPages && outputPanel_) { OutputControls(p); return; }
            if (workspace_ == ExportPages) {
                if (!review_) {
                    p.Section(Format(L"%d selected · %zu total", nsel, model_.size()));
                    p.Label(L"Extract saves the selected pages. Split or combine uses your page list.");
                    p.Buttons({{0,outputs_ ? L"Resume file list" : L"Split or combine…",[this] {
                        if (outputs_) { outputPanel_ = true; FocusOutput(fileIndex_,outputPage_); }
                        else OutputSetup(SinglePages);
                    }},{0,L"Extract selected…",[this] { Extract(); }}});
                    p.Section(L"From saved files");
                    p.Buttons({{ui::Icon::Export, L"Create ordered PDF…", [this] {
                        FinishText();
                        extract_ = false;
                        ReviewSavedCopy(CopyReviewAction::Pack);
                    }}});
                }
                if (!review_) ScanPanel(p);
                ReviewPanel(p);
                p.Section(Format(L"All %zu pages", model_.size()));
                p.Buttons({{ui::Icon::Export,L"Save a copy…",[this] { SaveAs(); }}});
                p.Label(L"Saving rebuilds the PDF and may invalidate signatures. Cover boxes leave underlying content accessible.");
                InfoPanel(p);
                return;
            }
            p.Section(nsel > 1 ? Format(L"%d pages selected", nsel) : Format(L"Page %d selected", current_+1));
            p.Buttons({{ui::Icon::RotateLeft, L"Left", [this] { RotateSel(false); }, false, true, L"Rotate left"},
                       {ui::Icon::Rotate, L"Right", [this] { RotateSel(true); }, false, true, L"Rotate right"},
                       {ui::Icon::Delete, L"Delete", [this] { DeleteSel(); }, false, nsel < (int)model_.size(), L"Delete pages"}});
            p.Buttons({{ui::Icon::Up, L"Move up", [this] { MoveSel(-1); }, false, !sel_.empty() && sel_.front() > 0},
                       {ui::Icon::Down, L"Move down", [this] { MoveSel(1); }, false, !sel_.empty() && sel_.back() + 1 < (int)model_.size()}});
            p.Buttons({{0,L"Extract selected…",[this] { Extract(); },false,nsel>0}});
            p.Section(L"Entire document");
            p.Buttons({{ui::Icon::RotateLeft, L"All left", [this] { RotateAll(false); }, false, true, L"Rotate every page left"},
                       {ui::Icon::Rotate, L"All right", [this] { RotateAll(true); }, false, true, L"Rotate every page right"}});
            AssemblyPanel(p);
            p.Label(L"Saving rebuilds the PDF. Edits may invalidate digital signatures. Cover boxes leave underlying content accessible.");
            if (!overview_) p.Label(L"Drag thumbnails to reorder pages. Use Ctrl or Shift to select several.");
            return;
        }
        TextFieldControls(p);
        if (workspace_ == FillPages) {
            p.Section(L"Add to this page");
            p.Buttons({{0, L"Text box", [this] { SetTool(kText); }}});
            FormPanel(p);
            return;
        }
        p.Section(L"Add markup");
        p.Buttons({{ui::Icon::Pen,L"Ink",[this] { SetTool(kInk); }},
                   {0,L"Text box",[this] { SetTool(kText); }},
                   {ui::Icon::Highlight,L"Highlight",[this] { SetTool(kHighlight); }}});
        int t = CurrentTool();
        MarkPanel(p);
        Annot* a = Selected();
        Kind k = a ? a->kind : ToolKind(t);
        bool styled = a ? a->kind != Kind::Cover : (t >= kText && t <= kArrow);
        if (styled) {
            p.Section(a ? L"Selected markup" : L"Style");
            p.Swatches(L"Colour", {Rgb(0xE81123), Rgb(0xFF8C00), Rgb(0xFFD800), Rgb(0x16C60C), Rgb(0x0078D4), Rgb(0x886CE4), Rgb(0x000000), Rgb(0xFFFFFF)},
                       a ? a->color : ColorFor(k), [this, k](D2D1_COLOR_F c, bool final) { SetStyle(k, &c, nullptr, nullptr, final); });
            if (k == Kind::Text)
                p.Slider(L"Font size", 6, 72, a ? a->fontSize : fontSize_, [](float v) { return Format(L"%.0f pt", v); },
                         [this, k](float v, bool final) { SetStyle(k, nullptr, nullptr, &v, final); }, 1, 14);
            else if (k != Kind::Highlight)
                p.Slider(L"Line width", 0.5f, 12, a ? a->width : width_, [](float v) { return Format(L"%.1f pt", v); },
                         [this, k](float v, bool final) { SetStyle(k, nullptr, &v, nullptr, final); }, 0.5f, 2);
        }
        if (k == Kind::Cover && (t == kCover || a)) {
            p.Section(L"Cover box");
            p.Segmented(L"Fill", {{0, L"White"}, {0, L"Black"}}, (a ? a->color.r < .5f : coverBlack_) ? 1 : 0, [this](int i) {
                coverBlack_ = i == 1;
                if (Annot* s = Selected(); s && s->kind == Kind::Cover) { D2D1_COLOR_F c = coverBlack_ ? Rgb(0) : Rgb(0xFFFFFF); SetStyle(Kind::Cover, &c, nullptr, nullptr, true); }
            });
        }
        p.Label(t == kText ? L"Click to place text. Enter adds a line. Esc finishes typing." :
                t == kInk ? L"Drag to draw on the page." :
                t == kSelect ? L"Click a mark to select it. Drag moves it, Delete removes it." :
                L"Drag on the page to draw it.");
    }

    // ---------------------------------------------------------------- rendering
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        viewW_ = rc.right; viewH_ = rc.bottom;
        ui::Painter p(dc, th, DWrite());
        if (scanProof_) { DrawScan(dc,p); return; }
        UploadPending(dc);
        ++frame_;
        if (overview_) {
            DrawOverview(dc,p);
            RetireInvisible();
            return;
        }
        // Submit the main page first, even when many thumbnail jobs are waiting.
        D2D1_RECT_F pr = PageRect();
        if (pr.right > pr.left && pr.bottom > pr.top) {
            dc->PushAxisAlignedClip(D2D1::RectF(kSideW, 0, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
            DrawPage(dc, p, current_, pr, false);
            dc->PopAxisAlignedClip();
        }
        for (int i : {current_,current_-1,current_+1}) PrioritizeThumb(i,kThumbW);
        // ---- sidebar
        p.FillRound(D2D1::RectF(0, 0, kSideW, viewH_), 0, th.rowAlt);
        p.FillRound(D2D1::RectF(kSideW - 1, 0, kSideW, viewH_), 0, th.border);
        p.Text(Format(L"%d / %zu", current_+1, model_.size()), {36,0,kSideW-36,kPageNav}, 13, th.text, 1);
        p.Text(L"‹", {0,0,36,kPageNav}, 20, current_ ? th.text : th.textDim, 1);
        p.Text(L"›", {kSideW-36,0,kSideW,kPageNav}, 20, current_+1 < int(model_.size()) ? th.text : th.textDim, 1);
        LayoutThumbs();
        sideScroll_ = std::clamp(sideScroll_, 0.f, std::max(0.f, thumbsH_ - viewH_ + 20));
        dc->PushAxisAlignedClip(D2D1::RectF(0, kPageNav, kSideW - 1, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        for (int i = 0; i < (int)model_.size(); ++i) {
            D2D1_RECT_F r = ThumbRect(i);
            if (r.bottom < -20 || r.top > viewH_ + 20) continue;
            bool sel = std::find(sel_.begin(), sel_.end(), i) != sel_.end();
            if (sel) p.FillRound(D2D1::RectF(r.left - 6, r.top - 6, r.right + 6, r.bottom + 22), ui::Tok::RadiusSm, th.selection);
            if (dragFrom_ >= 0 && sel && dragging_) dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 0.4f), nullptr);
            DrawPage(dc, p, i, r, true);
            if (dragFrom_ >= 0 && sel && dragging_) dc->PopLayer();
            p.Text(std::to_wstring(i + 1), D2D1::RectF(r.left, r.bottom + 2, r.right, r.bottom + 20), 12.f, sel ? th.text : th.textDim, 1);
        }
        if (dragging_ && dropAt_ >= 0) {   // insertion marker
            float y = dropAt_ < (int)model_.size() ? ThumbRect(dropAt_).top - kThumbGap / 2 + 4 : ThumbRect((int)model_.size() - 1).bottom + 24;
            p.FillRound(D2D1::RectF(16, y - 1.5f, kSideW - 16, y + 1.5f), 1.5f, th.accent);
        }
        dc->PopAxisAlignedClip();
        RetireInvisible();
    }

    void DescribeCanvas(std::vector<ui::Node>& out) override {
        if (!loaded_ || model_.empty() || scanProof_ || overview_) return;
        CanvasNode(out, 20, ui::NodeRole::Button, L"Previous page", {0,0,36,kPageNav}).enabled = current_ > 0;
        CanvasNode(out, 21, ui::NodeRole::Button, L"Next page", {kSideW-36,0,kSideW,kPageNav}).enabled = current_+1 < int(model_.size());
    }
    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_) return false;
        if (scanProof_) return true;
        if (overview_) return OverviewMouse(msg,pt,wp);
        if (pageDrag_ && msg == WM_MOUSEWHEEL) return true;
        bool inSide = pt.x < kSideW && !pageDrag_;
        if (msg == WM_MOUSEWHEEL) {
            if (inSide) { sideScroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 90; Invalidate(); }
            else { int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -1 : 1; Show(std::clamp(current_ + d, 0, (int)model_.size() - 1), true); }
            return true;
        }
        if (msg == WM_RBUTTONUP && SaveBlockedReason()) return true;
        if (msg == WM_RBUTTONUP && !textEdit_ && dragFrom_ < 0 && !pageDrag_) { ContextMenu(inSide, pt); return true; }
        if ((inSide && !pageDrag_) || dragFrom_ >= 0) return SideMouse(msg, pt, wp);
        bool used = PageMouse(msg, pt, wp);
        pageDrag_ = drawing_ || moving_;
        return used;
    }

    // Right-click on a page or a thumbnail: what the panel and keys do to the selected pages, in one place.
    void ContextMenu(bool side, D2D1_POINT_2F pt, bool keepSelection = false) {
        FinishText();
        if (side && scanId_) ResetFind();
        if (side || keepSelection) { PickOnly(); RebuildPanel(); Invalidate(); }
        if (!keepSelection && side) {   // the thumbnail under the pointer joins / becomes the selection
            int i = ThumbAt(pt.y);
            D2D1_RECT_F r = ThumbRect(i);
            if (i >= 0 && i < (int)model_.size() && pt.y >= r.top - kThumbGap / 2 && pt.y <= r.bottom + kThumbGap / 2 &&
                std::find(sel_.begin(), sel_.end(), i) == sel_.end()) { sel_ = {i}; current_ = i; RebuildPanel(); Invalidate(); }
        } else if (!keepSelection) {
            int k = HitAnnot(ToPage(pt));
            if (k >= 0) { EndFill(); SetTool(kSelect); }
            PickMark(k >= 0 ? model_[current_].annots[k].id : 0,false);
        }
        enum : UINT { kDelMark = 1, kRotL, kRotR, kRotAllL, kRotAllR, kUp, kDown, kExtract, kDelete, kInsert, kAll, kSplit, kSaveAs, kDuplicate, kDupMark };
        size_t n = sel_.size();
        std::wstring what = n > 1 ? Format(L" (%zu pages)", n) : std::wstring();
        Menu m;
        if (selAnnot_) {
            m.Add(kDupMark, L"Duplicate markup", keys::First(L"edit.duplicate"));
            m.Add(kDelMark, L"Delete markup", L"Delete");
            m.Separator();
        }
        m.Add(kRotL, L"Rotate left" + what, L"", n > 0);
        m.Add(kRotR, L"Rotate right" + what, L"", n > 0);
        Menu& all = m.Sub(L"Rotate all pages");
        all.Add(kRotAllL, L"Rotate left");
        all.Add(kRotAllR, L"Rotate right");
        m.Separator();
        m.Add(kUp, L"Move up", overview_ ? keys::First(L"edit.pdf_move_up") : L"", n > 0 && sel_.front() > 0);
        m.Add(kDown, L"Move down", overview_ ? keys::First(L"edit.pdf_move_down") : L"", n > 0 && sel_.back() < (int)model_.size() - 1);
        m.Add(kExtract, L"Extract to a new PDF…", L"", n > 0);
        m.Add(kDelete, n > 1 ? Format(L"Delete %zu pages", n) : std::wstring(L"Delete page"), selAnnot_ ? L"" : L"Delete", n > 0 && n < model_.size());
        m.Separator();
        m.Add(kInsert, L"Insert PDFs or pictures…");
        m.Add(kDuplicate, L"Duplicate selected pages", selAnnot_ ? L"" : keys::First(L"edit.duplicate"));
        m.Add(kAll, L"Select all pages", keys::First(L"doc.select_all"));
        m.Add(kSplit, L"Split into separate PDFs");
        m.Separator();
        m.Add(kSaveAs, L"Save a copy…", keys::First(L"edit.save_as"));
        POINT sp;
        GetCursorPos(&sp);
        if (keepSelection && pt.x == 0 && pt.y == 0) {
            RECT rc{};
            GetWindowRect(Hwnd(),&rc);
            sp = {(rc.left+rc.right)/2,(rc.top+rc.bottom)/2};
        }
        switch (m.Show(Hwnd(), sp)) {
        case kDelMark: DeleteMarkup(); break;
        case kDupMark: DuplicateMarks(); break;
        case kRotL: RotateSel(false); break;
        case kRotR: RotateSel(true); break;
        case kRotAllL: RotateAll(false); break;
        case kRotAllR: RotateAll(true); break;
        case kUp: MoveSel(-1); break;
        case kDown: MoveSel(1); break;
        case kExtract: Extract(); break;
        case kDelete: DeleteSel(); break;
        case kInsert: PickAndInsert(); break;
        case kDuplicate: DuplicatePages(); break;
        case kAll: sel_.clear(); for (int i = 0; i < (int)model_.size(); ++i) sel_.push_back(i); RebuildPanel(); Invalidate(); break;
        case kSplit: OutputSetup(SinglePages); break;
        case kSaveAs: SaveAs(); break;
        }
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
        if (!loaded_ || overview_ || pt.x < kSideW) return nullptr;
        int t = CurrentTool();
        if (fill_ != Fill::None) return LoadCursor(nullptr,IDC_CROSS);
        if (t == kText) return LoadCursor(nullptr, IDC_IBEAM);
        if (t != kSelect) return LoadCursor(nullptr, IDC_CROSS);
        if (HitAnnot(ToPage(pt)) >= 0) return LoadCursor(nullptr, IDC_SIZEALL);
        return nullptr;
    }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (scanProof_) {
            if (vk==VK_ESCAPE) { ClearScan(); RebuildPanel(); Invalidate(); }
            return true;
        }
        if (!loaded_) return false;
        if (textEdit_) {
            Annot* a = FindAnnot(textId_);
            if (!a) { textEdit_ = false; return false; }
            if (keys::Is(L"doc.select_all",vk,ctrl,shift)) {
                replacingText_ = true;
                Note(L"Field selected. Type to replace the text.");
                Invalidate();
                return true;
            }
            if (keys::Is(L"edit.undo",vk,ctrl,shift) || keys::Is(L"edit.redo",vk,ctrl,shift) ||
                keys::Is(L"edit.save",vk,ctrl,shift) || keys::Is(L"edit.save_as",vk,ctrl,shift)) {
                FinishText();
                return false;
            }
            switch (vk) {
            case VK_ESCAPE: FinishText(); return true;
            case VK_RETURN: TypeInField(*a,L'\n'); return true;
            case VK_BACK:
                a->textWidth = 0;
                if (replacingText_) { a->text.clear(); replacingText_ = false; }
                else if (!a->text.empty()) {
                    bool pair = IS_LOW_SURROGATE(a->text.back());
                    a->text.pop_back();
                    if (pair && !a->text.empty() && IS_HIGH_SURROGATE(a->text.back())) a->text.pop_back();
                }
                Invalidate();
                return true;
            }
            return !ctrl;   // characters arrive as WM_CHAR
        }
        if (vk == VK_ESCAPE && fill_ != Fill::None) {
            CancelPageGesture();
            ChooseFill(Fill::None);
            return true;
        }
        if (dragFrom_ >= 0 || moving_ || drawing_) {
            if (vk == VK_ESCAPE) CancelCanvasGesture();
            return true;
        }
        if (SaveBlockedReason() && (vk==VK_DELETE || keys::Is(L"edit.duplicate",vk,ctrl,shift) ||
                                    keys::Is(L"menu",vk,ctrl,shift))) { Note(SaveBlockedReason(),true); return true; }
        if (overview_) {
            int move = keys::Is(L"edit.pdf_move_up", vk, ctrl, shift) ? -1 :
                       keys::Is(L"edit.pdf_move_down", vk, ctrl, shift) ? 1 : 0;
            if (move) {
                if (auto reason = SaveBlockedReason()) Note(reason, true);
                else MoveSel(move);
                return true;
            }
        }
        if (overview_ && keys::Is(L"menu",vk,ctrl,shift)) { ContextMenu(false,{},true); return true; }
        if (keys::Is(L"edit.duplicate",vk,ctrl,shift)) {
            if (Selected()) DuplicateMarks();
            else DuplicatePages();
            return true;
        }
        if (Selected() && !ctrl && vk >= VK_LEFT && vk <= VK_DOWN) {
            NudgeMarks(vk,shift);
            return true;
        }
        if (vk == VK_DELETE) {
            if (selAnnot_) { DeleteMarkup(); return true; }
            if (workspace_ != Organize) { NoteInfo(L"Choose Pages to delete a page."); return true; }
            if (!sel_.empty() && sel_.size() < model_.size()) { DeleteSel(); return true; }
            return true;
        }
        if (vk == VK_ESCAPE && selAnnot_) { PickOnly(); RebuildPanel(); Invalidate(); return true; }
        if (overview_ && (vk==VK_UP || vk==VK_DOWN || vk==VK_PRIOR || vk==VK_NEXT)) {
            int step = Columns();
            if (vk==VK_PRIOR || vk==VK_NEXT) step *= std::max(1,int(viewH_/kGridRow));
            Navigate(std::clamp(current_ + (vk==VK_UP || vk==VK_PRIOR ? -step : step),0,int(model_.size())-1),shift);
            return true;
        }
        if (vk == VK_PRIOR || vk == VK_UP || vk == VK_LEFT) { if (vk != VK_LEFT || !ctrl) { Navigate(std::max(0, current_ - 1), shift); return true; } }
        if (vk == VK_NEXT || vk == VK_DOWN || vk == VK_RIGHT) { Navigate(std::min((int)model_.size() - 1, current_ + 1), shift); return true; }
        if (vk == VK_HOME) { Navigate(0, shift); return true; }
        if (vk == VK_END) { Navigate((int)model_.size() - 1, shift); return true; }
        if (ctrl && keys::Is(L"doc.select_all", vk, ctrl, shift)) { sel_.clear(); for (int i = 0; i < (int)model_.size(); ++i) sel_.push_back(i); RebuildPanel(); Invalidate(); return true; }
        return false;
    }
    bool OnChar(wchar_t ch) override {
        if (!textEdit_) return false;
        Annot* a = FindAnnot(textId_);
        if (!a || ch < 0x20) return true;
        TypeInField(*a,ch);
        return true;
    }

    std::wstring StatusText() override {
        if (!loaded_) return {};
        const PageRef& p = model_[current_];
        return Format(L"Page %d of %zu · %.0f × %.0f pt%s · %zu markup", current_ + 1, model_.size(), p.DW(), p.DH(),
                      p.rot ? Format(L" · rotated %d°", p.rot * 90).c_str() : L"", p.annots.size());
    }

    // ---------------------------------------------------------------- saving
    std::wstring ConfirmSaveText() override {
        return L"Cover boxes leave the original content accessible. Rebuilding a PDF can invalidate digital signatures. A document language, opening layout or XMP data is not kept.";
    }
    std::vector<SaveFormat> SaveFormats() override { return {{L"PDF copy (visual covers only; edits may invalidate signatures)", L"pdf"}}; }
    int FormatForExt(const std::wstring& ext) override { return failed_ ? -1 : ext == L"pdf" ? 0 : -1; }
    std::wstring SuggestedSaveName() override {
        std::wstring n = FileName();
        size_t d = n.find_last_of(L'.');
        std::wstring stem = d == std::wstring::npos ? n : n.substr(0, d);
        return stem + (extract_ ? L" (pages).pdf" : L" (edited).pdf");
    }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (originalRisks_ & Encrypted) { err=L"Use the original viewer to keep PDF encryption."; extract_=false; return {}; }
        if (NewCopyOnly() && r.overwrite) { err = L"Save a new copy to protect the original."; return {}; }
        if (!loaded_ || failed_) { err = L"nothing to save"; extract_ = false; return {}; }
        FinishText();
        auto m = std::make_shared<Model>();
        if (extract_ && !r.overwrite) for (int i : sel_) m->push_back(model_[i]);
        else { *m = model_; extract_ = false; }
        if (m->empty()) { err = L"no pages"; extract_ = false; return {}; }
        auto eng = eng_;
        savedSubset_ = extract_;
        extract_ = false;
        auto meta = std::make_shared<PdfMeta>(meta_);
        auto proof = savedSubset_ ? nullptr : review_;
        return [m, eng, meta, proof, replacing=r.overwrite](const std::wstring& tmp, Job& job, std::wstring& e) {
            if (replacing && !SafeReplacement(*eng,job,e)) return false;
            if (proof) return WriteReviewed(*proof,tmp,job,e);
            bool ok = false;
            double t0 = NowMs();
            OnEngineAndWait([&] { ok = BuildAndSave(*eng, *m, tmp, e, job, meta.get()); });
            Log(L"edit.pdf: saved %zu pages in %.1f ms (%s)", m->size(), NowMs() - t0, ok ? L"ok" : e.c_str());
            return ok;
        };
    }
    void OnSaved(const SaveRequest&) override {
        ResetOutputs();
        outputPanel_ = false;
        review_.reset();
        if (savedSubset_) {
            // Extracted pages became the document being edited (the shell switched to the new file).
            Model sub;
            for (int i : sel_) sub.push_back(model_[i]);
            model_ = std::move(sub);
            sel_ = {0};
            current_ = 0;
            ResetFind();
            History().Clear();
            sideScroll_ = gridScroll_ = 0;
            Note(Format(L"Extracted %zu page%s — now editing %s", model_.size(), model_.size() == 1 ? L"" : L"s", FileName().c_str()));
            RebuildPanel();
        }
        savedSubset_ = false;
    }

    void OnClose() override {
        review_.reset();
        ResetFind();
        storedMark_ = {};
        auto eng = eng_;
        if (eng) {
            eng->closed = true;
            docs::PdfEngineRun([eng] {
                for (auto& s : eng->sources) {
                    if (s->doc) g_api.FPDF_CloseDocument(s->doc);
                    if (s->file != INVALID_HANDLE_VALUE) CloseHandle(s->file);
                }
                eng->sources.clear();
            }, false);
        }
        if (bridge_) { std::lock_guard<std::mutex> l(bridge_->mx); bridge_->win = nullptr; bridge_->pending.clear(); }
        bitmaps_.clear();
        model_.clear();
        History().Clear();
    }
    void OnDeviceLost() override {
        for (auto& b : scanBmp_) b.Reset();
        bitmaps_.clear();
        bitmapBytes_ = 0;
        failedRenders_.clear();
        // In-flight renders are CPU pixels and can be uploaded on the new device.
    }

    std::wstring TestCommand(const std::wstring& cmd) override {
        if (cmd == L"scan_size") return Format(L"sample=%d dpi=%d bytes=%llu estimate=%llu ",int(bool(scanProof_)),
            scanProof_?scanProof_->dpi:0,scanProof_?scanProof_->bytes:0,scanProof_?scanProof_->estimate:0)+scanResult_;
        if (cmd == L"marks" && loaded_) return MarkInfo();
        if (cmd == L"review") return Format(L"reviewed=%d risks=%u digest=%llu bytes=%u ",
            int(bool(review_)),originalRisks_,review_ ? review_->digest : 0,review_ ? review_->bytes : 0)
            + (review_ ? review_->summary+L" "+RiskLabels(review_->risks) : RiskLabels(originalRisks_));
        if (cmd == L"findstate") {
            size_t count=matches_ ? matches_->hits.size() : 0;
            size_t boxes=count ? matches_->hits[activeHit_].boxes.size() : 0;
            return Format(L"found=%zu boxes=%zu busy=%d page=%d scan=%d ",count,boxes,int(bool(findStop_)),current_+1,int(scanId_!=0))+findNote_;
        }
        if (cmd == L"copiedtext" && GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD",nullptr,0))
            return L"copied="+doc::ClipboardText(Hwnd()).substr(0,128);
        if (cmd == L"form") return Format(L"stored=%d strokes=%zu protected=%d",int(!storedMark_.pts.empty()),
            storedMark_.pts.empty() ? size_t(0) : storedMark_.breaks.size()+1,int(signatureRisk_));
        if (cmd == L"workspace" && loaded_)
            return Format(L"page=%d source=%d selection=%zu overview=%d peak-bitmap=%zu peak-pending=%zu",
                current_+1,model_[current_].index+1,sel_.size(),int(overview_),peakBitmaps_,peakPending_);
        if (cmd == L"expect:render-budget") {
            bool ok = pendingBytes_ <= (40u << 20) && bitmapBytes_ <= (64u << 20) &&
                      requested_.size() <= 8 && bitmaps_.size() <= 160;
            return Format(L"%s cache %zu bytes, reserved %zu, queued %zu",
                          ok ? L"PASS" : L"FAIL", bitmapBytes_, pendingBytes_, requested_.size());
        }
        if (cmd.rfind(L"page:", 0) == 0) { Show(std::clamp(_wtoi(cmd.c_str() + 5) - 1, 0, (int)model_.size() - 1), true); return L"ok"; }
        if (cmd.rfind(L"select:", 0) == 0) {   // select:1,3,4 (1-based)
            sel_.clear();
            for (const wchar_t* q = cmd.c_str() + 7; *q;) { sel_.push_back(_wtoi(q) - 1); while (*q && *q != L',') ++q; if (*q) ++q; }
            std::sort(sel_.begin(), sel_.end());
            current_ = sel_.empty() ? 0 : sel_.front();
            RebuildPanel();
            return L"ok";
        }
        if (cmd == L"rotate_all_right") { RotateAll(true); return L"ok"; }
        if (cmd == L"rotate_all_left") { RotateAll(false); return L"ok"; }
        if (cmd.starts_with(L"cover:") && loaded_) {   // cover:page,x0,y0,x1,y1 in points on the page as shown
            int page = 0;
            float x0, y0, x1, y1;
            if (swscanf_s(cmd.c_str() + 6, L"%d,%f,%f,%f,%f", &page, &x0, &y0, &x1, &y1) != 5 || page < 1 || page > int(model_.size())) return L"FAIL cover";
            Model before = model_;
            Annot a;
            a.id = nextId_++; a.kind = Kind::Cover; a.color = coverBlack_ ? Rgb(0) : Rgb(0xFFFFFF); a.pts = {{x0, y0}, {x1, y1}};
            model_[page - 1].annots.push_back(std::move(a));
            Commit(L"Cover box", std::move(before));
            return L"covered";
        }
        if (cmd == L"files") return OutputInfo();
        if (cmd.starts_with(L"stop_after:")) { testStopAfter_=size_t(_wtoi(cmd.c_str()+11)); return L"armed"; }
        // Preserve the unattended test steps through the same planner and writer.
        if (cmd.starts_with(L"split:")) {
            OutputSetup(cmd.starts_with(L"split:every=") ? EveryN : cmd.starts_with(L"split:ranges=") ? SeparateRanges : SinglePages);
            if (outputMode_ == EveryN) splitEvery_ = std::clamp(_wtoi(cmd.c_str()+12),1,10000);
            if (outputMode_ == SeparateRanges) splitRanges_ = cmd.substr(13);
            ReviewOutputs(false,true);
            return L"split started";
        }
        if (cmd.rfind(L"meta:", 0) == 0) {   // meta:title=..., meta:author=..., meta:remove=1
            std::wstring kv = cmd.substr(5), k = kv.substr(0, kv.find(L'=')), v = kv.find(L'=') == std::wstring::npos ? L"" : kv.substr(kv.find(L'=') + 1);
            if (k == L"remove") SetRemoveMeta(v == L"1");
            else if (k == L"title") SetMetaField(&PdfMeta::title, v, L"Title");
            else if (k == L"author") SetMetaField(&PdfMeta::author, v, L"Author");
            else if (k == L"subject") SetMetaField(&PdfMeta::subject, v, L"Subject");
            else if (k == L"keywords") SetMetaField(&PdfMeta::keywords, v, L"Keywords");
            else return L"FAIL unknown meta field " + k;
            return L"ok";
        }
        if (cmd == L"meta") return L"title \"" + meta_.title + L"\" author \"" + meta_.author + L"\" creator \"" + meta_.creator +
                                   L"\" producer \"" + meta_.producer + L"\"" + (meta_.remove ? L" (remove)" : L"");
        if (cmd == L"rotate_right") { RotateSel(true); return L"ok"; }
        if (cmd == L"rotate_left") { RotateSel(false); return L"ok"; }
        if (cmd == L"delete") { DeleteSel(); return L"ok"; }
        if (cmd.rfind(L"move:", 0) == 0) {   // move:<from 1-based>,<to 1-based position>
            int a = _wtoi(cmd.c_str() + 5) - 1, b = _wtoi(cmd.c_str() + cmd.find(L',') + 1) - 1;
            sel_ = {a};
            MoveTo(b > a ? b + 1 : b);
            return Info();
        }
        if (cmd.rfind(L"drop:",0) == 0) {
            std::vector<std::wstring> paths;
            for (size_t i=5, j; i<cmd.size(); i=j+1) {
                j = cmd.find(L'|',i);
                paths.push_back(cmd.substr(i,j-i));
                if (j == std::wstring::npos) break;
            }
            OnDropFiles(paths,{});
            return L"drop";
        }
        if (cmd.rfind(L"insert:", 0) == 0) { InsertFiles({cmd.substr(7)}); return L"insert started"; }
        if (cmd == L"extract") { Extract(); return L"extract"; }
        if (cmd == L"extract_next") { extract_ = true; return L"the next Save as extracts the selected pages"; }
        if (cmd == L"info") return Info();
        if (cmd == L"area:side") { testSide_ = true; return L"test coordinates: thumbnail sidebar"; }
        if (cmd == L"area:page") { testSide_ = false; return L"test coordinates: page"; }
        if (cmd.rfind(L"expect:pages=", 0) == 0) {
            size_t n = (size_t)_wtoi(cmd.c_str() + 13);
            return Format(L"%s pages %zu", model_.size() == n ? L"PASS" : L"FAIL", model_.size());
        }
        return L"unknown command " + cmd;
    }
    D2D1_RECT_F TestArea() override {
        if (overview_) return EditorWindow::TestArea();
        if (testSide_) return D2D1::RectF(0, 0, kSideW, viewH_);
        D2D1_RECT_F r = PageRect();
        return r.right > r.left ? r : EditorWindow::TestArea();
    }

private:
#include "edit/edit_pdf_workspace.h"
#include "edit/edit_pdf_forms.h"
#include "edit/edit_pdf_markup.h"
#include "edit/edit_pdf_find.h"
#include "edit/edit_pdf_review.h"
#include "edit/edit_pdf_outputs.h"
#include "edit/edit_pdf_scans.h"
#include "edit/edit_pdf_redact.h"
    // ---------------------------------------------------------------- geometry
    D2D1_RECT_F PageRect() const {
        if (model_.empty()) return {};
        const PageRef& p = model_[current_];
        float aw = viewW_ - kSideW - 48, ah = viewH_ - 48;
        if (aw < 20 || ah < 20) return {};
        float s = std::min(aw / p.DW(), ah / p.DH());
        float w = p.DW() * s, h = p.DH() * s;
        float x = kSideW + (viewW_ - kSideW - w) / 2, y = (viewH_ - h) / 2;
        return D2D1::RectF(std::round(x), std::round(y), std::round(x + w), std::round(y + h));
    }
    float PageScale() const { D2D1_RECT_F r = PageRect(); return model_.empty() ? 1.f : (r.right - r.left) / model_[current_].DW(); }
    D2D1_POINT_2F ToPage(D2D1_POINT_2F v) const { D2D1_RECT_F r = PageRect(); float s = PageScale(); return {(v.x - r.left) / s, (v.y - r.top) / s}; }
    static constexpr float kPageNav = 36;
    void LayoutThumbs() {
        thumbY_.resize(model_.size());
        float y = kPageNav + 16;
        for (size_t i = 0; i < model_.size(); ++i) {
            thumbY_[i] = y;
            y += kThumbW * model_[i].DH() / model_[i].DW() + kThumbGap;
        }
        thumbsH_ = y;
    }
    D2D1_RECT_F ThumbRect(int i) const {
        float h = kThumbW * model_[i].DH() / model_[i].DW(), x = (kSideW - kThumbW) / 2, y = thumbY_[i] - sideScroll_;
        return D2D1::RectF(x, y, x + kThumbW, y + h);
    }
    int ThumbAt(float y) const {
        for (int i = 0; i < (int)model_.size(); ++i) {
            float top = thumbY_[i] - sideScroll_ - kThumbGap / 2, h = kThumbW * model_[i].DH() / model_[i].DW() + kThumbGap;
            if (y >= top && y < top + h) return i;
        }
        return y < 0 ? 0 : (int)model_.size() - 1;
    }

    // ---------------------------------------------------------------- page bitmaps
    static std::wstring Key(const PageRef& p, int w) { return Format(L"%d:%d:%d:%d", p.src, p.index, p.rot, w); }

    void DrawPage(ID2D1DeviceContext* dc, ui::Painter& p, int i, const D2D1_RECT_F& r, bool thumb) {
        const PageRef& pg = DisplayPage(i);
        const Theme& th = GetTheme();
        p.FillRound(D2D1::RectF(r.left + 1, r.top + 2, r.right + 1, r.bottom + 2), 0, Rgb(0x000000, th.dark ? 0.4f : 0.12f));
        int wpx = int(std::clamp((r.right - r.left) * Scale() + .5f, 1.f, 4096.f));
        // buckets so a little resizing doesn't re-render
        int bucket = thumb ? wpx : std::max(64, (wpx + 63) / 64 * 64);
        std::wstring key = Key(pg, bucket);
        auto it = bitmaps_.find(key);
        if (!thumb) mainPage_ = key;
        if (it != bitmaps_.end()) it->second.used = frame_;
        ID2D1Bitmap* bmp = it != bitmaps_.end() ? it->second.bitmap.Get() : nullptr;
        if (!bmp) {
            // nearest other size of the same page while the right one renders
            std::wstring prefix = Format(L"%d:%d:%d:", pg.src, pg.index, pg.rot);
            for (auto& kv : bitmaps_) if (kv.first.rfind(prefix, 0) == 0) { bmp = kv.second.bitmap.Get(); break; }
            Request(pg, bucket, thumb);
        }
        if (bmp) dc->DrawBitmap(bmp, r, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        else p.FillRound(r, 0, Rgb(0xFFFFFF));
        // markup on top (both in thumbnails and the page view)
        float s = (r.right - r.left) / pg.DW();
        D2D1::Matrix3x2F old;
        dc->GetTransform(&old);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(r.left, r.top) * old);
        dc->PushAxisAlignedClip(D2D1::RectF(0, 0, pg.DW(), pg.DH()), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (!thumb) HighlightHit(dc,p,pg);
        for (auto& a : pg.annots) DrawAnnot(dc, p, a, !thumb && textEdit_ && a.id == textId_);
        // Draw selection outlines last, even for a mark underneath an opaque cover.
        if (!thumb && selAnnot_) for (auto& a : pg.annots) if (Picked(a.id)) {
            auto b = MarkBox(a);
            dc->DrawRectangle(D2D1::RectF(b.left-2,b.top-2,b.right+2,b.bottom+2),p.Brush(GetTheme().accent),
                              (a.id == selAnnot_ ? 1.6f : 1.f) / std::max(.01f,s));
        }
        if (!thumb && live_.pts.size()) DrawAnnot(dc, p, live_, false);
        dc->PopAxisAlignedClip();
        dc->SetTransform(old);
    }

    void DrawAnnot(ID2D1DeviceContext* dc, ui::Painter& p, const Annot& a, bool editing) {
        if (a.pts.empty()) return;
        auto rectOf = [&] {
            D2D1_POINT_2F p0 = a.pts.front(), p1 = a.pts.back();
            return D2D1::RectF(std::min(p0.x, p1.x), std::min(p0.y, p1.y), std::max(p0.x, p1.x), std::max(p0.y, p1.y));
        };
        ID2D1SolidColorBrush* br = p.Brush(a.color);
        switch (a.kind) {
        case Kind::Highlight: {
            // multiply-like: translucent fill
            dc->FillRectangle(rectOf(), p.Brush(ui::WithAlpha(a.color, 0.4f)));
            break;
        }
        case Kind::Cover: dc->FillRectangle(rectOf(), br); break;
        case Kind::Rect: dc->DrawRectangle(rectOf(), br, a.width, Round()); break;
        case Kind::Line: case Kind::Arrow: {
            D2D1_POINT_2F p0 = a.pts.front(), p1 = a.pts.back();
            dc->DrawLine(p0, p1, br, a.width, Round());
            if (a.kind == Kind::Arrow) {
                float dx = p1.x - p0.x, dy = p1.y - p0.y, len = std::max(0.001f, std::sqrt(dx * dx + dy * dy));
                float ux = dx / len, uy = dy / len, hl = std::max(8.f, a.width * 4), hw = hl * 0.55f;
                ComPtr<ID2D1PathGeometry> g;
                D2D()->CreatePathGeometry(&g);
                ComPtr<ID2D1GeometrySink> sk;
                if (g && SUCCEEDED(g->Open(&sk))) {
                    sk->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine({p1.x - ux * hl + uy * hw, p1.y - uy * hl - ux * hw});
                    sk->AddLine({p1.x - ux * hl - uy * hw, p1.y - uy * hl + ux * hw});
                    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sk->Close();
                    dc->FillGeometry(g.Get(), br);
                }
            }
            break;
        }
        case Kind::Ink: {
            for (size_t k = 1; k < a.pts.size(); ++k)
                if (!std::binary_search(a.breaks.begin(),a.breaks.end(),k))
                    dc->DrawLine(a.pts[k - 1], a.pts[k], br, a.width, Round());
            if (a.pts.size() == 1) dc->FillEllipse(D2D1::Ellipse(a.pts[0], a.width / 2, a.width / 2), br);
            break;
        }
        case Kind::Text: {
            if (!textFmt_ || textFmtSize_ != a.fontSize) {
                textFmt_.Reset();
                DWrite()->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, a.fontSize, L"", &textFmt_);
                if (textFmt_) {
                    textFmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    textFmt_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, a.fontSize * 1.2f, a.fontSize * 0.92f);
                }
                textFmtSize_ = a.fontSize;
            }
            std::wstring t = a.text;
            if (editing && replacingText_) dc->FillRectangle(Bounds(a), p.Brush(ui::WithAlpha(GetTheme().accent,0.25f)));
            if (editing) t += L"|";
            if (t.empty()) t = L" ";
            if (textFmt_) dc->DrawText(t.c_str(), (UINT32)t.size(), textFmt_.Get(), D2D1::RectF(a.pts[0].x, a.pts[0].y, a.pts[0].x + 4000, a.pts[0].y + 4000), br);
            if (editing) dc->DrawRectangle(Bounds(a), p.Brush(ui::WithAlpha(GetTheme().accent, 0.9f)), 0.75f);
            break;
        }
        }
    }
    ID2D1StrokeStyle* Round() {
        if (!round_) {
            D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
            D2D()->CreateStrokeStyle(sp, nullptr, 0, &round_);
        }
        return round_.Get();
    }

    void Request(const PageRef& pg, int bucket, bool thumb) {
        const std::wstring key = Key(pg, bucket);
        if (auto it = requested_.find(key); it != requested_.end()) {
            it->second.frame = frame_;
            return;
        }
        if (auto it = failedRenders_.find(key); it != failedRenders_.end()) {
            it->second = frame_; // retry on revisit, never spin on a broken page
            return;
        }
        // Charge bytes before dispatch, including completed CPU buffers waiting
        // for the next paint. Cap either dimension before converting to int.
        double ratio = double(pg.DH()) / pg.DW();
        if (!std::isfinite(ratio) || ratio <= 0) return;
        const double maxPixels = thumb ? 262144.0 : 6291456.0;
        const double w = std::min({double(bucket), 4096.0 / ratio, std::sqrt(maxPixels / ratio)});
        const int wpx = std::max(1, int(w));
        const int hpx = std::clamp(int(std::round(w * ratio)), 1, 4096);
        const size_t bytes = size_t(wpx) * hpx * 4;
        if (requested_.size() >= (thumb ? 7u : 8u) || pendingBytes_ + bytes > (40u << 20)) return;
        auto proof = pg.src<0 ? review_ : nullptr;
        if (pg.src<0 && !proof) return;
        int src = proof ? 0 : pg.src, index = pg.index, rot = pg.rot;
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        requested_.emplace(key, PageRequest{cancel, bytes, frame_});
        pendingBytes_ += bytes;
        peakPending_ = std::max(peakPending_,pendingBytes_);
        docs::PdfEngineRun([proof, eng = proof ? proof->engine : eng_, br = bridge_, key, src, index, rot, wpx, hpx, bytes, cancel] {
            if (eng->closed) return;
            std::shared_ptr<std::vector<uint8_t>> px;
            if (!cancel->load() && src < (int)eng->sources.size() && g_api.ok) {
                try { px = std::make_shared<std::vector<uint8_t>>(bytes); } catch (...) {}
                if (px) {
                    FPDF_PAGE page = g_api.FPDF_LoadPage(eng->sources[src]->doc, index);
                    FPDF_BITMAP bmp = page ? g_api.FPDFBitmap_CreateEx(wpx, hpx, FPDFBitmap_BGRx, px->data(), wpx * 4) : nullptr;
                    if (bmp) {
                        g_api.FPDFBitmap_FillRect(bmp, 0, 0, wpx, hpx, 0xFFFFFFFF);
                        g_api.FPDF_RenderPageBitmap(bmp, page, 0, 0, wpx, hpx, rot, FPDF_ANNOT | FPDF_LCD_TEXT);
                        g_api.FPDFBitmap_Destroy(bmp);
                    } else px.reset();
                    if (page) g_api.FPDF_ClosePage(page);
                }
            }
            // Even cancellation returns a completion to retire its reservation.
            if (cancel->load()) px.reset();
            std::lock_guard<std::mutex> l(br->mx);
            if (!br->win) return;
            br->pending.push_back({key, (UINT)wpx, (UINT)hpx, std::move(px)});
            br->win->Invalidate();
        }, thumb);
    }
    void UploadPending(ID2D1DeviceContext* dc) {
        std::vector<Pending> list;
        { std::lock_guard<std::mutex> l(bridge_->mx); list.swap(bridge_->pending); }
        for (auto& p : list) {
            auto request = requested_.extract(p.key);
            if (request.empty()) continue;
            const size_t bytes = request.mapped().bytes;
            pendingBytes_ -= bytes;
            if (request.mapped().cancel->load()) continue;
            while (bitmapBytes_ + bytes > (64u << 20) || bitmaps_.size() >= 160) {
                auto oldest = bitmaps_.end();
                for (auto it = bitmaps_.begin(); it != bitmaps_.end(); ++it) {
                    if (it->first == mainPage_) continue;
                    if (oldest == bitmaps_.end() || it->second.used < oldest->second.used) oldest = it;
                }
                if (oldest == bitmaps_.end()) break;
                bitmapBytes_ -= oldest->second.bytes;
                bitmaps_.erase(oldest);
            }
            ComPtr<ID2D1Bitmap> b;
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (p.px && SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(p.w, p.h), p.px->data(), p.w * 4, bp, &b))) {
                bitmaps_.emplace(p.key, CachedPage{std::move(b), bytes, frame_});
                bitmapBytes_ += bytes;
                peakBitmaps_ = std::max(peakBitmaps_,bitmapBytes_);
            } else {
                failedRenders_[p.key] = frame_;
                Note(L"Couldn't draw a page. Revisit it to retry.", true);
            }
        }
    }
    // ---------------------------------------------------------------- mouse: sidebar
    bool SideMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        switch (msg) {
        case WM_LBUTTONDOWN: {
            FinishText();
            if (pt.y < kPageNav) {
                if (pt.x < 36 && current_ > 0) Navigate(current_ - 1, false);
                if (pt.x > kSideW - 36 && current_ + 1 < int(model_.size())) Navigate(current_ + 1, false);
                return true;
            }
            int i = ThumbAt(pt.y);
            if (scanId_ && scanId_!=model_[i].id) ResetFind();
            D2D1_RECT_F r = ThumbRect(i);
            if (pt.y < r.top - kThumbGap / 2 || pt.y > r.bottom + kThumbGap / 2) return true;
            if (wp & MK_CONTROL) {
                auto it = std::find(sel_.begin(), sel_.end(), i);
                if (it != sel_.end() && sel_.size() > 1) sel_.erase(it); else if (it == sel_.end()) sel_.push_back(i);
                std::sort(sel_.begin(), sel_.end());
                current_ = std::binary_search(sel_.begin(),sel_.end(),i) ? i : sel_.front();
            } else if (wp & MK_SHIFT) {
                int a = std::min(current_, i), b = std::max(current_, i);
                sel_.clear();
                for (int k = a; k <= b; ++k) sel_.push_back(k);
                current_ = i;
            } else {
                if (std::find(sel_.begin(), sel_.end(), i) == sel_.end()) sel_ = {i};
                current_ = i;
                if (!SaveBlockedReason()) dragFrom_ = i;
                dragStart_ = pt;
            }
            PickOnly();
            RebuildPanel();
            Invalidate();
            return true;
        }
        case WM_MOUSEMOVE:
            if (dragFrom_ >= 0 && (wp & MK_LBUTTON)) {
                if (!dragging_ && std::fabs(pt.y - dragStart_.y) > 6) dragging_ = true;
                if (dragging_) {
                    int i = ThumbAt(pt.y);
                    D2D1_RECT_F r = ThumbRect(i);
                    dropAt_ = pt.y > (r.top + r.bottom) / 2 ? i + 1 : i;
                    if (pt.y < kPageNav + 20) sideScroll_ -= 12;
                    if (pt.y > viewH_ - 20) sideScroll_ += 12;
                    Invalidate();
                }
                return true;
            }
            return false;
        case WM_LBUTTONUP:
            if (dragging_ && dropAt_ >= 0) MoveTo(dropAt_);
            else if (dragFrom_ >= 0 && !dragging_) { sel_ = {dragFrom_}; RebuildPanel(); }
            dragFrom_ = -1;
            dragging_ = false;
            dropAt_ = -1;
            Invalidate();
            return true;
        }
        return false;
    }

    // ---------------------------------------------------------------- mouse: page
    bool PageMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        int t = CurrentTool();
        D2D1_POINT_2F q = ToPage(pt);
        const PageRef& pg = model_[current_];
        q.x = std::clamp(q.x, 0.f, pg.DW());
        q.y = std::clamp(q.y, 0.f, pg.DH());
        switch (msg) {
        case WM_LBUTTONDBLCLK:
            if (t == kSelect && !textEdit_ && Selected() && Selected()->kind == Kind::Text) {
                EditExistingText();
                return true;
            }
            return false;
        case WM_LBUTTONDOWN:
            if (!ui::InRect(PageRect(),pt)) { FinishText(); return true; }
            if (fill_ != Fill::None && fill_ != Fill::Draw) { PlaceField(q); return true; }
            if (textEdit_) {
                Annot* a = FindAnnot(textId_);
                if (a && ui::InRect(Bounds(*a), q)) return true;
                FinishText();
                if (t == kText) return true;   // a click outside ends the text box
            }
            if (t == kSelect) {
                int k = HitAnnot(q);
                uint32_t id = k >= 0 ? model_[current_].annots[k].id : 0;
                PickMark(id, (wp & (MK_CONTROL | MK_SHIFT)) != 0);
                if (Picked(id)) { moveStart_ = q; moving_ = true; dragMarks_ = {}; }
                return true;
            }
            if (t == kText) {
                Model before = model_;
                Annot a;
                a.id = nextId_++;
                a.kind = Kind::Text;
                a.pts = {q};
                a.color = colors_[(int)Kind::Text];
                a.fontSize = fontSize_;
                model_[current_].annots.push_back(a);
                textEdit_ = true;
                existingText_ = replacingText_ = false;
                textId_ = a.id;
                textBefore_ = std::move(before);
                PickOnly(a.id);
                RebuildPanel();
                Invalidate();
                return true;
            }
            live_ = Annot{};
            live_.id = nextId_++;
            live_.kind = ToolKind(t);
            live_.pts = {q, q};
            live_.color = live_.kind == Kind::Cover ? (coverBlack_ ? Rgb(0) : Rgb(0xFFFFFF)) : colors_[(int)live_.kind];
            live_.width = width_;
            if (fill_ == Fill::Draw) { live_.color = Rgb(0x203b66); live_.width = 1.6f; }
            if (live_.kind == Kind::Ink) live_.pts = {q};
            drawing_ = true;
            Invalidate();
            return true;
        case WM_MOUSEMOVE:
            if (moving_ && (wp & MK_LBUTTON)) {
                if (!dragMarks_.page) {
                    if (std::hypot(q.x-moveStart_.x,q.y-moveStart_.y) * PageScale() < 2.f) return true;
                    dragMarks_ = BeforeMarks();
                }
                auto shift = ShiftMarks(q.x-moveStart_.x,q.y-moveStart_.y);
                moveStart_.x += shift.x;
                moveStart_.y += shift.y;
                Invalidate();
                return true;
            }
            if (drawing_ && (wp & MK_LBUTTON)) {
                if (live_.pts.size() >= 32768) return true;
                if (live_.kind == Kind::Ink) { if (live_.pts.empty() || std::fabs(live_.pts.back().x - q.x) + std::fabs(live_.pts.back().y - q.y) > 0.8f) live_.pts.push_back(q); }
                else live_.pts.back() = q;
                Invalidate();
                return true;
            }
            return false;
        case WM_LBUTTONUP:
            if (moving_) {
                moving_ = false;
                if (dragMarks_.page && !SameAnnots(dragMarks_.marks, model_[current_].annots))
                    FinishMarks(L"Move markup", std::move(dragMarks_));
                dragMarks_ = {};
                return true;
            }
            if (drawing_) {
                drawing_ = false;
                D2D1_RECT_F b = Bounds(live_);
                bool tiny = live_.kind != Kind::Ink && (b.right - b.left) < 4 + live_.width && (b.bottom - b.top) < 4 + live_.width;
                if (fill_ == Fill::Draw) AddStroke();
                else if (!tiny) {
                    Model before = model_;
                    model_[current_].annots.push_back(live_);
                    PickOnly();
                    Commit(KindName(live_.kind), std::move(before));
                }
                live_ = Annot{};
                Invalidate();
                return true;
            }
            return false;
        }
        return false;
    }

    // ---------------------------------------------------------------- edits
    void Commit(const std::wstring& label, Model before) {
        ResetFind();
        auto b = std::make_shared<Model>(std::move(before));
        auto a = std::make_shared<Model>(model_);
        PushUndo(label, [this, b] { RestoreModel(*b); }, [this, a] { RestoreModel(*a); });
        if (overview_) RevealTile();
        RebuildPanel();
        Invalidate();
    }
    void FixSelection() {
        if (model_.empty()) return;
        current_ = std::clamp(current_, 0, (int)model_.size() - 1);
        sel_.erase(std::remove_if(sel_.begin(), sel_.end(), [&](int i) { return i >= (int)model_.size(); }), sel_.end());
        if (sel_.empty()) sel_ = {current_};
        textEdit_ = false;
        if (!Selected()) PickOnly();
    }
    void FinishText() {
        if (!textEdit_) return;
        textEdit_ = replacingText_ = false;
        Annot* a = FindAnnot(textId_);
        if (a) {
            // trim; an empty box just disappears
            while (!a->text.empty() && (a->text.back() == L'\n' || a->text.back() == L' ')) a->text.pop_back();
            if (a->text.empty()) {
                for (auto& pg : model_) pg.annots.erase(std::remove_if(pg.annots.begin(), pg.annots.end(), [&](const Annot& x) { return x.id == textId_; }), pg.annots.end());
                PickOnly();
                if (existingText_) Commit(L"Delete field",std::move(textBefore_));
                textBefore_.clear();
                RebuildPanel();
                Invalidate();
                return;
            }
            MeasureField(*a);
            if (existingText_) {
                for (auto& prior : textBefore_[current_].annots)
                    if (prior.id == a->id && prior.text == a->text && prior.fontSize == a->fontSize &&
                        prior.color.r == a->color.r && prior.color.g == a->color.g && prior.color.b == a->color.b) {
                        textBefore_.clear();
                        RebuildPanel();
                        Invalidate();
                        return;
                    }
            }
        }
        Commit(L"Text box", std::move(textBefore_));
        textBefore_.clear();
    }
    void RotateSel(bool cw) {
        if (SaveBlockedReason()) return;
        FinishText();
        Model before = model_;
        for (int i : sel_) {
            PageRef& p = model_[i];
            if (cw) TurnCw(p.annots, p.DH()); else TurnCcw(p.annots, p.DW());
            p.rot = (p.rot + (cw ? 1 : 3)) % 4;
        }
        Commit(cw ? L"Rotate right" : L"Rotate left", std::move(before));
    }
    void RotateAll(bool cw) {
        sel_.clear();
        for (int i = 0; i < (int)model_.size(); ++i) sel_.push_back(i);
        RotateSel(cw);
    }

    // ---------------------------------------------------------------- document info
    void InfoPanel(Panel& p) {
        p.Section(L"Document info");
        p.Toggle(L"Clear document properties", meta_.remove, [this](bool on) { SetRemoveMeta(on); });
        if (meta_.remove) {
            p.Label(L"Clears document information and standard XMP metadata streams. Text, annotations and embedded files can still contain personal information.");
            return;
        }
        p.TextBox(L"Title", meta_.title, [this](const std::wstring& t) { SetMetaField(&PdfMeta::title, t, L"Title"); });
        p.TextBox(L"Author", meta_.author, [this](const std::wstring& t) { SetMetaField(&PdfMeta::author, t, L"Author"); });
        p.TextBox(L"Subject", meta_.subject, [this](const std::wstring& t) { SetMetaField(&PdfMeta::subject, t, L"Subject"); });
        p.TextBox(L"Keywords", meta_.keywords, [this](const std::wstring& t) { SetMetaField(&PdfMeta::keywords, t, L"Keywords"); });
    }
    void SetMetaField(std::wstring PdfMeta::*f, const std::wstring& v, const wchar_t* label) {
        if (meta_.*f == v) return;
        std::wstring old = meta_.*f;
        meta_.*f = v;
        PushUndo(label, [this, f, old] { meta_.*f = old; }, [this, f, v] { meta_.*f = v; });
        RebuildPanel();
    }
    void SetRemoveMeta(bool on) {
        if (meta_.remove == on) return;
        meta_.remove = on;
        PushUndo(on ? L"Clear document properties" : L"Keep document properties", [this, on] { meta_.remove = !on; }, [this, on] { meta_.remove = on; });
        RebuildPanel();
    }
    void DeleteSel() {
        FinishText();
        if (sel_.empty()) return;
        if (sel_.size() >= model_.size()) { Note(L"A PDF needs at least one page"); return; }
        Model before = model_;
        size_t write = 0;
        for (size_t i=0; i<model_.size(); ++i) {
            if (std::binary_search(sel_.begin(),sel_.end(),int(i))) continue;
            if (write != i) model_[write] = std::move(model_[i]);
            ++write;
        }
        model_.resize(write);
        PickOnly();
        int keep = std::min(sel_.front(), (int)model_.size() - 1);
        size_t n = sel_.size();
        sel_ = {keep};
        current_ = keep;
        Commit(n > 1 ? Format(L"Delete %zu pages", n) : L"Delete page", std::move(before));
    }
    void MoveSel(int dir) {
        if (sel_.empty() || (dir < 0 && sel_.front() == 0) ||
            (dir > 0 && sel_.back()+1 == int(model_.size()))) return;
        MoveTo(dir < 0 ? sel_.front() - 1 : sel_.back() + 2);
    }
    // Move the selected pages so they start at insertion point `at` (0..n, in the current order).
    void MoveTo(int at) {
        FinishText();
        at = std::clamp(at, 0, (int)model_.size());
        Model before = model_, moved, rest;
        int before_at = 0;
        for (int i = 0; i < (int)model_.size(); ++i) {
            bool s = std::binary_search(sel_.begin(),sel_.end(),i);
            (s ? moved : rest).push_back(model_[i]);
            if (!s && i < at) ++before_at;
        }
        if (moved.empty()) return;
        rest.insert(rest.begin() + before_at, moved.begin(), moved.end());
        bool same = true;
        for (size_t i = 0; i < rest.size(); ++i) same &= rest[i].id == model_[i].id;
        if (same) return;
        const auto active = model_[current_].id;
        model_ = std::move(rest);
        sel_.clear();
        for (int k = 0; k < (int)moved.size(); ++k) sel_.push_back(before_at + k);
        current_ = sel_.front();
        for (int k : sel_) if (model_[k].id == active) current_ = k;
        Commit(moved.size() > 1 ? L"Move pages" : L"Move page", std::move(before));
        Show(current_,false);
    }
#include "edit/edit_pdf_assembly.h"
    void Extract() {
        if (sel_.empty()) return;
        OutputSetup(SelectedCopy);
        if (outputPanel_ && outputMode_ == SelectedCopy) ReviewOutputs();
    }
    void DeleteMarkup() {
        if (!Selected()) return;
        auto before = BeforeMarks();
        std::erase_if(model_[current_].annots,[this](const Annot& a) { return Picked(a.id); });
        PickOnly();
        FinishMarks(L"Delete markup",std::move(before));
    }
    void SetStyle(Kind k, const D2D1_COLOR_F* c, const float* w, const float* fs, bool final) {
        if (c) colors_[(int)k] = *c;
        if (w) width_ = *w;
        if (fs) fontSize_ = *fs;
        if (Selected()) {
            // FinishText owns the whole insertion, including style changes
            // while typing. A separate undo here could resurrect an empty box.
            if (!textEdit_ && !styleBefore_) styleBefore_ = BeforeMarks();
            for (auto& a : model_[current_].annots) if (Picked(a.id) &&
                (a.kind == k || (StrokeKind(k) && StrokeKind(a.kind)))) {
                if (c) a.color = *c;
                if (w) a.width = *w;
                if (fs) {
                    a.fontSize = *fs;
                    a.textWidth = 0;
                    if (final && !textEdit_) MeasureField(a);
                }
            }
            if (final && styleBefore_) {
                auto b = std::move(*styleBefore_);
                styleBefore_.reset();
                FinishMarks(L"Style",std::move(b));
            }
        }
        Invalidate();
    }
    void Navigate(int target, bool extend) {
        if (extend) {
            int anchor = sel_.empty() ? current_ : current_ == sel_.front() ? sel_.back() : sel_.front();
            sel_.clear();
            for (int i = std::min(anchor, target); i <= std::max(anchor, target); ++i) sel_.push_back(i);
        }
        Show(target, !extend);
    }
    void Show(int i, bool select) {
        if (scanId_ && scanId_!=model_[i].id) ResetFind();
        if (i != current_) EndFill();
        FinishText();
        current_ = i;
        if (select) sel_ = {i};
        PickOnly();
        if (overview_) RevealTile();
        // keep the thumbnail visible
        LayoutThumbs();
        D2D1_RECT_F r = ThumbRect(i);
        if (r.top < kPageNav + 8) sideScroll_ += r.top - kPageNav - 8;
        if (r.bottom + 24 > viewH_) sideScroll_ += r.bottom + 24 - viewH_;
        RebuildPanel();
        Invalidate();
    }

    // ---------------------------------------------------------------- lookups
    Annot* FindAnnot(uint32_t id) {
        if (!id) return nullptr;
        for (auto& pg : model_) for (auto& a : pg.annots) if (a.id == id) return &a;
        return nullptr;
    }
    Annot* Selected() {   // only markup on the page being shown counts as selected
        if (!selAnnot_ || model_.empty()) return nullptr;
        for (auto& a : model_[current_].annots) if (a.id == selAnnot_) return &a;
        return nullptr;
    }
    static bool SameAnnots(const std::vector<Annot>& a, const std::vector<Annot>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].pts.size() != b[i].pts.size()) return false;
            for (size_t k = 0; k < a[i].pts.size(); ++k)
                if (a[i].pts[k].x != b[i].pts[k].x || a[i].pts[k].y != b[i].pts[k].y) return false;
        }
        return true;
    }
    static Kind ToolKind(int t) {
        switch (t) {
        case kText: return Kind::Text; case kHighlight: return Kind::Highlight; case kInk: return Kind::Ink;
        case kLine: return Kind::Line; case kArrow: return Kind::Arrow; case kCover: return Kind::Cover; default: return Kind::Rect;
        }
    }
    static std::wstring KindName(Kind k) {
        switch (k) {
        case Kind::Text: return L"Text box"; case Kind::Highlight: return L"Highlight"; case Kind::Ink: return L"Ink";
        case Kind::Rect: return L"Rectangle"; case Kind::Line: return L"Line"; case Kind::Arrow: return L"Arrow"; case Kind::Cover: return L"Cover box";
        }
        return L"";
    }
    D2D1_COLOR_F ColorFor(Kind k) const { return colors_[(int)k]; }
    std::wstring Info() const {
        std::wstring s = Format(L"%zu pages:", model_.size());
        for (size_t i = 0; i < model_.size() && i < 12; ++i)
            s += Format(L" [%d.%d r%d a%zu]", model_[i].src, model_[i].index + 1, model_[i].rot * 90, model_[i].annots.size());
        return s;
    }

    std::shared_ptr<Engine> eng_;
    std::shared_ptr<Bridge> bridge_;
    Model model_;
    PdfMeta meta_;
    uint32_t nextId_ = 1;
    std::vector<int> sel_;
    int current_ = 0;
    bool loaded_ = false, failed_ = false, insertAtEnd_ = false, extract_ = false, savedSubset_ = false;
    // bitmaps
    struct CachedPage { ComPtr<ID2D1Bitmap> bitmap; size_t bytes; uint64_t used; };
    struct PageRequest { std::shared_ptr<std::atomic<bool>> cancel; size_t bytes; uint64_t frame; };
    std::map<std::wstring, CachedPage> bitmaps_;
    std::map<std::wstring, PageRequest> requested_;
    std::map<std::wstring, uint64_t> failedRenders_;
    size_t bitmapBytes_ = 0, pendingBytes_ = 0;
    uint64_t frame_ = 0;
    std::wstring mainPage_;
    // view
    float viewW_ = 100, viewH_ = 100, sideScroll_ = 0, thumbsH_ = 0;
    std::vector<float> thumbY_;
    int dragFrom_ = -1, dropAt_ = -1;
    bool dragging_ = false, pageDrag_ = false;
    D2D1_POINT_2F dragStart_{};
    // markup
    D2D1_COLOR_F colors_[7] = {Rgb(0x151515), Rgb(0xFFD800), Rgb(0x0078D4), Rgb(0xE81123), Rgb(0xE81123), Rgb(0xE81123), Rgb(0xFFFFFF)};
    float width_ = 2.f, fontSize_ = 14.f;
    bool coverBlack_ = false, testSide_ = false;
    Annot live_;
    bool drawing_ = false, moving_ = false, textEdit_ = false;
    uint32_t selAnnot_ = 0, textId_ = 0;
    D2D1_POINT_2F moveStart_{};
    Model textBefore_;
    std::optional<MarkEdit> styleBefore_;
    ComPtr<IDWriteTextFormat> textFmt_;
    float textFmtSize_ = 0;
    ComPtr<ID2D1StrokeStyle> round_;
};

bool MatchPdf(const FileInfo& f) { return !f.isDir && f.ext == L"pdf"; }

} // namespace

void RegisterPdfEditor() {
    RegisterEditor({L"edit.pdf", L"PDF", L"pdf",
                    L"Pages: rotate (selected / all), delete, reorder (drag), duplicate, insert PDFs or JPEG/PNG pictures, extract pages to a new PDF, split (every N pages / "
                    L"ranges); edit or clear document properties (title, author, subject, keywords); markup: text box, "
                    L"highlight, freehand ink, rectangle, line, arrow, cover box (hides content visually - not secure redaction). "
                    L"Saved as ordinary PDF content every viewer shows.",
                    MatchPdf, [](const EditorContext& c) { return Launch(std::make_unique<PdfEditor>(), c); }});
}

// ================================================================================================ quick actions (edit_quick.h)
namespace {
// A private engine for one quick action: sources are opened and closed on the PDF thread.
struct QuickEngine {
    Engine e;
    ~QuickEngine() {
        OnEngineAndWait([this] {
            for (auto& s : e.sources) {
                if (s->doc) g_api.FPDF_CloseDocument(s->doc);
                if (s->file != INVALID_HANDLE_VALUE) CloseHandle(s->file);
            }
            e.sources.clear();
        });
    }
    // Opens every file and appends its pages to m; meta of the first file into *meta.
    bool Open(const std::vector<std::wstring>& in, Model& m, PdfMeta* meta, std::wstring& err, Job* job = nullptr) {
        bool ok = true;
        OnEngineAndWait([&] {
            uint32_t id = 1;
            for (size_t f = 0; f < in.size() && ok; ++f) {
                int idx = -1;
                std::vector<D2D1_SIZE_F> sizes;
                std::wstring e2;
                if (!OpenSource(e, in[f], &idx, sizes, e2, job)) { ok = false; err = NameOf(in[f]) + L": " + e2; break; }
                if (f == 0 && meta) *meta = ReadMeta(e.sources[idx]->doc);
                for (size_t i = 0; i < sizes.size(); ++i) m.push_back({id++, idx, (int)i, 0, sizes[i].width, sizes[i].height, {}});
            }
        });
        if (ok && m.empty()) { ok = false; err = L"the PDF has no pages"; }
        return ok;
    }
};
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
// Never borrow a predictable sibling path for a temporary output.
bool SaveModel(Engine& e, const Model& m, const std::wstring& out, const PdfMeta& meta, Job& job, std::wstring& err) {
    if (Exists(out)) { err = NameOf(out) + L" already exists"; return false; }
    EditSaveStage stage;
    if (DWORD error = stage.Create(out)) { err=SysErrorText(error); return false; }
    bool ok = false;
    OnEngineAndWait([&] { ok = BuildAndSave(e, m, stage.File(), err, job, &meta); });
    if (ok && (job.Cancelled() || !MoveFileExW(stage.File().c_str(),out.c_str(),0))) {
        ok = false;
        err = L"couldn't write " + NameOf(out);
    }
    if (!ok && job.Cancelled()) err = L"cancelled";
    return ok;
}
} // namespace

bool WritePdfPack(const std::vector<PackMember>& members, const std::wstring& out, Job& job, std::wstring& err) {
    if (members.empty() || members.size() > 64) { err = L"Choose 1 to 64 inputs."; return false; }
    // Close PDFium documents before their temporary image PDFs are removed.
    std::vector<std::unique_ptr<EditSaveStage>> images;
    QuickEngine engine;
    Model pages;
    PdfMeta meta;
    uint64_t inputBytes = 0;
    for (const auto& item : members) {
        if (job.Cancelled()) { err = L"cancelled"; return false; }
        auto revision = ReadEditFileRevision(item.path);
        if (!revision.Valid()) { err = NameOf(item.path) + L": " + SysErrorText(revision.error); return false; }
        inputBytes += uint64_t(revision.size);
        if (inputBytes > (uint64_t(512) << 20)) { err = L"Choose a smaller pack (512 MiB total input limit)."; return false; }
        std::wstring path = item.path;
        if (ExtOf(path) != L"pdf") {
            auto stage = std::make_unique<EditSaveStage>();
            DWORD e = stage->Create(out);
            if (e) { err = SysErrorText(e); return false; }
            if (!ImagesToPdf({path}, stage->File(), {true, 10, 32000000}, job, err)) { err = NameOf(path) + L": " + err; return false; }
            path = stage->File();
            images.push_back(std::move(stage));
        }
        Model source;
        if (!engine.Open({path}, source, pages.empty() ? &meta : nullptr, err, &job)) return false;
        std::vector<std::pair<int, int>> ranges;
        if (item.range.empty()) ranges.push_back({1, int(source.size())});
        else if (!ParsePageRanges(item.range, int(source.size()), ranges, err)) {
            err = NameOf(item.path) + L": " + err; return false;
        }
        for (auto [first, last] : ranges) {
            if (pages.size() + size_t(last - first + 1) > 10000) { err = L"PDF pack exceeds 10,000 output pages."; return false; }
            for (int i = first; i <= last; ++i) {
                PageRef page = source[size_t(i - 1)];
                page.id = uint32_t(pages.size() + 1);
                page.rot = item.rotation;
                pages.push_back(std::move(page));
            }
        }
    }
    return SaveModel(engine.e, pages, out, meta, job, err);
}

bool PdfMerge(const std::vector<std::wstring>& in, const std::wstring& out, Job& job, std::wstring& err) {
    if (in.size() < 2) { err = L"choose two or more PDFs to merge"; return false; }
    QuickEngine q;
    Model m;
    PdfMeta meta;
    job.Progress(0, L"Reading the PDFs…");
    if (!q.Open(in, m, &meta, err)) return false;
    return SaveModel(q.e, m, out, meta, job, err);
}

bool PdfSplit(const std::wstring& in, const PdfSplitSpec& spec, const std::wstring& outDir, std::vector<std::wstring>& outs,
              Job& job, std::wstring& err) {
    QuickEngine q;
    Model m;
    PdfMeta meta;
    job.Progress(0, L"Reading the PDF…");
    if (!q.Open({in}, m, &meta, err)) return false;
    std::vector<std::pair<int, int>> parts;
    if (!SplitParts((int)m.size(), spec, parts, err)) return false;
    return WriteParts(q.e, m, parts, in, outDir, meta, outs, job, err);
}

bool PdfRotate(const std::wstring& in, int quarter, const std::wstring& out, Job& job, std::wstring& err) {
    QuickEngine q;
    Model m;
    PdfMeta meta;
    job.Progress(0, L"Reading the PDF…");
    if (!q.Open({in}, m, &meta, err)) return false;
    for (auto& p : m) p.rot = ((quarter % 4) + 4) % 4;
    return SaveModel(q.e, m, out, meta, job, err);
}

bool PdfRemoveMetadata(const std::wstring& in, const std::wstring& out, Job& job, std::wstring& err) {
    QuickEngine q;
    Model m;
    job.Progress(0, L"Reading the PDF…");
    if (!q.Open({in}, m, nullptr, err)) return false;
    PdfMeta none;
    none.remove = true;
    return SaveModel(q.e, m, out, none, job, err);
}

bool PdfToPng(const std::wstring& in, int dpi, const std::wstring& outDir, std::vector<std::wstring>& outs, Job& job, std::wstring& err) {
    ComInit com;
    outs.clear();
    dpi = std::clamp(dpi <= 0 ? 150 : dpi, 36, 600);
    QuickEngine q;
    Model m;
    job.Progress(0, L"Reading the PDF…");
    if (!q.Open({in}, m, nullptr, err)) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"Windows Imaging isn't available"; return false; }
    QuickPdfBatch batch;
    batch.pending.reserve(m.size());
    bool ok = true;
    for (size_t i = 0; i < m.size() && ok; ++i) {
        if (job.Cancelled()) { ok = false; err = L"cancelled"; break; }
        job.Progress(float(i) / m.size(), Format(L"Page %zu of %zu", i + 1, m.size()));
        // pixels at the DPI, the page as shown (its own /Rotate applied); at most 16000 px a side
        double k = dpi / 72.0;
        k = std::min(k, 16000.0 / std::max(m[i].w, m[i].h));
        int w = std::max(1, (int)std::lround(m[i].w * k)), h = std::max(1, (int)std::lround(m[i].h * k));
        std::vector<uint8_t> px;
        try { px.resize(size_t(w) * h * 4); } catch (...) { ok = false; err = L"not enough memory for the page"; break; }
        bool rendered = false;
        OnEngineAndWait([&] {
            FPDF_PAGE pg = g_api.FPDF_LoadPage(q.e.sources[0]->doc, m[i].index);
            if (!pg) return;
            FPDF_BITMAP bmp = g_api.FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, px.data(), w * 4);
            if (bmp) {
                g_api.FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
                g_api.FPDF_RenderPageBitmap(bmp, pg, 0, 0, w, h, 0, FPDF_ANNOT);
                g_api.FPDFBitmap_Destroy(bmp);
                rendered = true;
            }
            g_api.FPDF_ClosePage(pg);
        });
        if (!rendered) { ok = false; err = Format(L"couldn't draw page %zu", i + 1); break; }
        std::wstring out = PartPath(in, outDir, Format(L"page %zu", i + 1), L"png");
        EditSaveStage stage;
        if (DWORD error = stage.Create(out)) { ok=false; err=SysErrorText(error); break; }
        const auto& tmp = stage.File();
        ComPtr<IWICBitmap> bm;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        ComPtr<IWICFormatConverter> conv;
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        HRESULT hr = wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, (UINT)px.size(), px.data(), &bm);
        if (SUCCEEDED(hr)) hr = wic->CreateStream(&st);
        if (SUCCEEDED(hr)) hr = st->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE);
        if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
        if (SUCCEEDED(hr)) hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fe, nullptr);
        if (SUCCEEDED(hr)) hr = fe->Initialize(nullptr);
        if (SUCCEEDED(hr)) hr = fe->SetSize(w, h);
        if (SUCCEEDED(hr)) hr = fe->SetResolution(dpi, dpi);
        if (SUCCEEDED(hr)) hr = fe->SetPixelFormat(&pf);
        if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv);
        if (SUCCEEDED(hr)) hr = conv->Initialize(bm.Get(), pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr)) hr = fe->WriteSource(conv.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = fe->Commit();
        if (SUCCEEDED(hr)) hr = enc->Commit();
        fe.Reset(); enc.Reset(); conv.Reset(); st.Reset();   // close the file before renaming it
        if (FAILED(hr)) { ok = false; err = L"couldn't write " + NameOf(out); break; }
        if (!batch.Add(stage,out,job,err)) { ok=false; break; }
        outs.push_back(out);
    }
    batch.complete = ok;
    if (!ok) outs.clear();
    return ok;
}

namespace {
// One picture decoded upright (EXIF orientation applied) and flattened on white: BGRx rows.
bool DecodeUpright(IWICImagingFactory* wic, const std::wstring& path, std::vector<uint8_t>& px, UINT& w, UINT& h, double& dpi,
                   uint64_t maxPixels, std::wstring& err) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &fr))) { err = NameOf(path) + L": Windows can't read this picture"; return false; }
    UINT rw = 0, rh = 0;
    fr->GetSize(&rw, &rh);
    if (maxPixels && uint64_t(rw) * rh > maxPixels) { err = L"Image exceeds the PDF pack pixel limit."; return false; }
    double dx = 96, dy = 96;
    fr->GetResolution(&dx, &dy);
    dpi = dx >= 96 ? dx : 96;
    img::Loaded probe;
    if (!img::ProbeImage(wic,path,probe,err)) return false;
    UINT orient = probe.src.orient;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        err = NameOf(path) + L": unsupported pixel format";
        return false;
    }
    std::vector<uint8_t> raw;
    try { raw.resize(size_t(rw) * rh * 4); } catch (...) { err = NameOf(path) + L" is too large"; return false; }
    if (FAILED(conv->CopyPixels(nullptr, rw * 4, (UINT)raw.size(), raw.data()))) { err = NameOf(path) + L": decode failed"; return false; }
    img::SourceInfo si;
    si.rawW = rw; si.rawH = rh; si.orient = orient;
    w = (UINT)si.W0(); h = (UINT)si.H0();
    D2D1_MATRIX_3X2_F toRaw = img::Inverse(img::OrientMatrix(si));
    px.resize(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            D2D1_POINT_2F s = img::Apply(toRaw, {x + 0.5f, y + 0.5f});
            UINT sx = std::min(rw - 1, (UINT)std::max(0.f, s.x)), sy = std::min(rh - 1, (UINT)std::max(0.f, s.y));
            const uint8_t* p = &raw[(size_t(sy) * rw + sx) * 4];
            uint8_t* o = &px[(size_t(y) * w + x) * 4];
            UINT ia = 255 - p[3];   // premultiplied over white
            o[0] = (uint8_t)std::min(255u, p[0] + ia); o[1] = (uint8_t)std::min(255u, p[1] + ia); o[2] = (uint8_t)std::min(255u, p[2] + ia); o[3] = 255;
        }
    return true;
}
// A JPEG's bytes for embedding without its private blocks: EXIF / XMP (APP1), IPTC (APP13) and comments go; JFIF (APP0),
// the colour profile (APP2) and Adobe's colour transform (APP14) stay. The picture data is untouched.
bool JpegWithoutMetadata(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER sz{};
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz) || sz.QuadPart > (1ll << 30)) { if (f != INVALID_HANDLE_VALUE) CloseHandle(f); return false; }
    std::string b((size_t)sz.QuadPart, '\0');
    DWORD got = 0;
    bool ok = ReadFile(f, b.data(), (DWORD)b.size(), &got, nullptr) && got == b.size();
    CloseHandle(f);
    auto u8 = [&](size_t i) { return (unsigned)(unsigned char)b[i]; };
    if (!ok || b.size() < 4 || u8(0) != 0xFF || u8(1) != 0xD8) return false;
    out.assign(b, 0, 2);
    size_t p = 2;
    while (p + 4 <= b.size() && u8(p) == 0xFF) {
        unsigned m = u8(p + 1);
        if (m == 0xDA) break;   // start of scan: the rest is picture data
        size_t len = (u8(p + 2) << 8) | u8(p + 3);
        if (len < 2 || p + 2 + len > b.size()) return false;
        if (!(m == 0xE1 || m == 0xED || m == 0xFE)) out.append(b, p, 2 + len);
        p += 2 + len;
    }
    out.append(b, p, std::string::npos);
    return true;
}
int MemBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size) {
    auto* s = static_cast<const std::string*>(param);
    if (pos + (uint64_t)size > s->size()) return 0;
    memcpy(buf, s->data() + pos, size);
    return 1;
}
// JPEGs PDFium can embed as they are (not CMYK); orientation and raw size so the page can turn it upright.
bool IsPlainJpeg(IWICImagingFactory* wic, const std::wstring& path, UINT& rw, UINT& rh, UINT& orient, double& dpi) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    GUID cf{};
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetContainerFormat(&cf)) || cf != GUID_ContainerFormatJpeg || FAILED(dec->GetFrame(0, &fr)))
        return false;
    WICPixelFormatGUID pf{};
    fr->GetPixelFormat(&pf);
    if (pf == GUID_WICPixelFormat32bppCMYK) return false;   // Adobe CMYK JPEGs: decoded instead
    fr->GetSize(&rw, &rh);
    double dx = 96, dy = 96;
    fr->GetResolution(&dx, &dy);
    dpi = dx >= 96 ? dx : 96;
    ComPtr<IWICMetadataQueryReader> qr;
    PROPVARIANT v;
    PropVariantInit(&v);
    orient = 1;
    if (SUCCEEDED(fr->GetMetadataQueryReader(&qr)) && SUCCEEDED(qr->GetMetadataByName(L"System.Photo.Orientation", &v)))
        orient = v.vt == VT_UI2 ? v.uiVal : v.vt == VT_UI4 ? v.ulVal : 1;
    PropVariantClear(&v);
    if (orient < 1 || orient > 8) orient = 1;
    return true;
}
} // namespace

bool ImagesToPdf(const std::vector<std::wstring>& in, const std::wstring& out, const ImagesToPdfOptions& o, Job& job, std::wstring& err) {
    ComInit com;
    if (in.empty()) { err = L"no pictures"; return false; }
    if (Exists(out)) { err = NameOf(out) + L" already exists"; return false; }
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"Windows Imaging isn't available"; return false; }
    FPDF_DOCUMENT doc = nullptr;
    bool ok = true;
    OnEngineAndWait([&] {
        if (!EnsureApi(err)) { ok = false; return; }
        if (!g_opt.Images()) { ok = false; err = L"this pdfium.dll can't add pictures"; return; }
        doc = g_api.FPDF_CreateNewDocument();
        if (!doc) { ok = false; err = L"couldn't create the document"; }
    });
    if (!ok) return false;
    const float mm = 72.f / 25.4f;
    for (size_t i = 0; i < in.size() && ok; ++i) {
        if (job.Cancelled()) { ok = false; err = L"cancelled"; break; }
        job.Progress(0.9f * i / in.size(), L"Adding " + NameOf(in[i]));
        UINT w = 0, h = 0, rw = 0, rh = 0, orient = 1;
        double dpi = 96;
        std::string jpegBytes;
        bool jpeg = IsPlainJpeg(wic.Get(), in[i], rw, rh, orient, dpi) && JpegWithoutMetadata(in[i], jpegBytes);
        img::SourceInfo si;
        si.rawW = rw; si.rawH = rh; si.orient = orient;
        if (jpeg && (!rw || !rh || (o.maxPixels && uint64_t(rw)*rh > o.maxPixels))) {
            err = NameOf(in[i]) + L" exceeds the PDF picture limit."; ok = false; break;
        }
        if (jpeg) { w = (UINT)si.W0(); h = (UINT)si.H0(); }
        std::vector<uint8_t> px;
        if (!jpeg && !DecodeUpright(wic.Get(), in[i], px, w, h, dpi, o.maxPixels, err)) { ok = false; break; }
        // page and the picture's place on it (PDF points, origin bottom-left)
        float pw, ph, iw, ih;
        if (o.a4) {
            bool land = w > h;
            pw = land ? 841.89f : 595.28f; ph = land ? 595.28f : 841.89f;
            float m = std::max(0.f, o.marginMm) * mm, k = std::min((pw - 2 * m) / w, (ph - 2 * m) / h);
            iw = w * k; ih = h * k;
        } else {
            pw = iw = float(w * 72.0 / dpi); ph = ih = float(h * 72.0 / dpi);
        }
        float x = (pw - iw) / 2, y = (ph - ih) / 2;
        // Image space (unit square, the raw picture's first row at the top) -> page: for a JPEG with an EXIF
        // orientation the matrix turns / mirrors it upright, so its bytes still go in unchanged.
        float mA = iw, mB = 0, mC = 0, mD = ih, mE = x, mF = y;
        if (jpeg && orient != 1) {
            D2D1_MATRIX_3X2_F om = img::OrientMatrix(si);
            auto place = [&](float u, float v) {
                D2D1_POINT_2F s = img::Apply(om, {u * rw, (1 - v) * rh});
                return D2D1_POINT_2F{x + s.x / w * iw, y + (1 - s.y / h) * ih};
            };
            D2D1_POINT_2F p0 = place(0, 0), pu = place(1, 0), pv = place(0, 1);
            mA = pu.x - p0.x; mB = pu.y - p0.y; mC = pv.x - p0.x; mD = pv.y - p0.y; mE = p0.x; mF = p0.y;
        }
        std::wstring path = in[i];
        OnEngineAndWait([&] {
            FPDF_PAGE pg = g_opt.FPDFPage_New(doc, (int)i, pw, ph);
            FPDF_PAGEOBJECT obj = pg ? g_opt.FPDFPageObj_NewImageObj(doc) : nullptr;
            if (!obj) { ok = false; err = L"couldn't add a page"; if (pg) g_api.FPDF_ClosePage(pg); return; }
            bool set = false;
            if (jpeg) {   // the JPEG's own picture data goes into the PDF (no re-encoding), without its EXIF / XMP
                FPDF_FILEACCESS acc{};
                acc.m_FileLen = (unsigned long)jpegBytes.size();
                acc.m_GetBlock = MemBlock;
                acc.m_Param = &jpegBytes;
                set = g_opt.FPDFImageObj_LoadJpegFileInline(&pg, 1, obj, &acc) != 0;
            } else {      // decoded pixels: PDFium's writer stores them Flate-compressed (lossless)
                FPDF_BITMAP bmp = g_api.FPDFBitmap_CreateEx((int)w, (int)h, FPDFBitmap_BGRx, px.data(), (int)w * 4);
                if (bmp) { set = g_opt.FPDFImageObj_SetBitmap(&pg, 1, obj, bmp) != 0; g_api.FPDFBitmap_Destroy(bmp); }
            }
            if (set) {
                g_opt.FPDFImageObj_SetMatrix(obj, mA, mB, mC, mD, mE, mF);
                g_api.FPDFPage_InsertObject(pg, obj);
                if (!g_api.FPDFPage_GenerateContent(pg)) { ok = false; err = L"couldn't write the page content"; }
            } else { ok = false; err = NameOf(path) + L": PDFium couldn't take this picture"; }
            g_api.FPDF_ClosePage(pg);
        });
    }
    EditSaveStage stage;
    if (ok) {
        if (DWORD error = stage.Create(out)) { ok = false; err = SysErrorText(error); }
    }
    if (ok) {
        const auto& tmp = stage.File();
        job.Progress(0.92f, L"Writing the PDF…");
        {
            FileWriter fw;
            if (!fw.Create(tmp, true)) { ok = false; err = L"can't create the output file"; }
            else {
                OnEngineAndWait([&] {
                    ok = g_api.FPDF_SaveAsCopy(doc, &fw, FPDF_NO_INCREMENTAL) && !fw.failed;
                    if (!ok) err = L"PDFium couldn't write the document";
                });
                PdfMeta meta;
                meta.creator = L"Pluto";
                if (ok) ok = RewriteInfo(fw, meta, err);
            }
        }   // close before publishing the finished file
        if (ok && job.Cancelled()) { ok = false; err = L"cancelled"; }
        if (ok && !MoveFileExW(tmp.c_str(), out.c_str(), 0)) { ok = false; err = L"couldn't write " + NameOf(out); }
    }
    OnEngineAndWait([&] { if (doc) g_api.FPDF_CloseDocument(doc); });
    if (ok) job.Progress(1, L"Done");
    return ok;
}

} // namespace glimpse::edit
#else
#include "edit/edit_quick.h"
namespace glimpse::edit {   // needs the docs module's PDF engine
void RegisterPdfEditor() {}
static bool NoPdf(std::wstring& err) { err = L"PDF support isn't part of this build"; return false; }
bool WritePdfPack(const std::vector<PackMember>&, const std::wstring&, Job&, std::wstring& err) { return NoPdf(err); }
bool PdfMerge(const std::vector<std::wstring>&, const std::wstring&, Job&, std::wstring& err) { return NoPdf(err); }
bool PdfSplit(const std::wstring&, const PdfSplitSpec&, const std::wstring&, std::vector<std::wstring>&, Job&, std::wstring& err) { return NoPdf(err); }
bool PdfRotate(const std::wstring&, int, const std::wstring&, Job&, std::wstring& err) { return NoPdf(err); }
bool PdfRemoveMetadata(const std::wstring&, const std::wstring&, Job&, std::wstring& err) { return NoPdf(err); }
bool PdfToPng(const std::wstring&, int, const std::wstring&, std::vector<std::wstring>&, Job&, std::wstring& err) { return NoPdf(err); }
bool ImagesToPdf(const std::vector<std::wstring>&, const std::wstring&, const ImagesToPdfOptions&, Job&, std::wstring& err) { return NoPdf(err); }
}
#endif
