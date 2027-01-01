// PDF previewer (PDFium). pdfium.dll is loaded lazily; because PDFium is not thread-safe every
// PDFium call runs on one persistent engine thread. Pages are laid out continuously (fit width),
// only visible pages (+1 around) are rendered at device-pixel resolution, progressively so a
// render for a page/file the user left can be abandoned midway.
//
// Interactivity: a floating page pill (prev / "Page x of y" - click to type a page / next, zoom - % +,
// fit width), text selection + copy (character boxes of visible pages are fetched once on the engine
// thread, so hit testing on the UI thread never waits for PDFium), clickable links (URI -> browser,
// GoTo -> scroll) and a context menu.
#include "core/thumbs.h"
#include "doc_common.h"
#ifdef GLIMPSE_WITH_IMAGE
#include "image/img_common.h"
#endif
#include <fpdfview.h>
#include <fpdf_doc.h>
#include <fpdf_progressive.h>
#include <fpdf_text.h>
#include <fpdf_catalog.h>
#include <fpdf_edit.h>
#include <fpdf_annot.h>
#include <fpdf_attachment.h>
#include <fpdf_formfill.h>
#include <fpdf_javascript.h>
#include <fpdf_signature.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <windowsx.h>

namespace glimpse {
namespace docs {
namespace {

// ---------------------------------------------------------------- PDFium function table
struct PdfApi {
#define PDF_FN(name) decltype(&::name) name = nullptr
    PDF_FN(FPDF_InitLibraryWithConfig);
    PDF_FN(FPDF_LoadCustomDocument);
    PDF_FN(FPDF_GetLastError);
    PDF_FN(FPDF_GetPageCount);
    PDF_FN(FPDF_GetPageSizeByIndexF);
    PDF_FN(FPDF_LoadPage);
    PDF_FN(FPDF_ClosePage);
    PDF_FN(FPDF_CloseDocument);
    PDF_FN(FPDFBitmap_CreateEx);
    PDF_FN(FPDFBitmap_FillRect);
    PDF_FN(FPDFBitmap_Destroy);
    PDF_FN(FPDF_RenderPageBitmap);
    PDF_FN(FPDF_RenderPageBitmap_Start);
    PDF_FN(FPDF_RenderPage_Continue);
    PDF_FN(FPDF_RenderPage_Close);
    // text + links (optional: without them the viewer still renders)
    PDF_FN(FPDF_PageToDevice);
    PDF_FN(FPDFText_LoadPage);
    PDF_FN(FPDFText_ClosePage);
    PDF_FN(FPDFText_CountChars);
    PDF_FN(FPDFText_GetUnicode);
    PDF_FN(FPDFText_GetCharBox);
    PDF_FN(FPDFText_GetText);
    PDF_FN(FPDFLink_LoadWebLinks);
    PDF_FN(FPDFLink_CountWebLinks);
    PDF_FN(FPDFLink_GetURL);
    PDF_FN(FPDFLink_CountRects);
    PDF_FN(FPDFLink_GetRect);
    PDF_FN(FPDFLink_CloseWebLinks);
    PDF_FN(FPDFLink_Enumerate);
    PDF_FN(FPDFLink_GetAnnotRect);
    PDF_FN(FPDFLink_GetAction);
    PDF_FN(FPDFLink_GetDest);
    PDF_FN(FPDFAction_GetType);
    PDF_FN(FPDFAction_GetURIPath);
    PDF_FN(FPDFAction_GetDest);
    PDF_FN(FPDFDest_GetDestPageIndex);
    PDF_FN(FPDFDest_GetLocationInPage);
    PDF_FN(FPDFText_FindStart);
    PDF_FN(FPDFText_FindNext);
    PDF_FN(FPDFText_GetSchResultIndex);
    PDF_FN(FPDFText_GetSchCount);
    PDF_FN(FPDFText_FindClose);
    // document info (optional)
    PDF_FN(FPDF_GetMetaText);
    PDF_FN(FPDF_GetFileVersion);
    PDF_FN(FPDF_GetSecurityHandlerRevision);
    PDF_FN(FPDFCatalog_IsTagged);
    // 2.2 advanced info (optional)
    PDF_FN(FPDF_GetDocPermissions); PDF_FN(FPDF_GetFormType); PDF_FN(FPDFDoc_GetAttachmentCount); PDF_FN(FPDF_GetSignatureCount);
    PDF_FN(FPDFDoc_GetJavaScriptActionCount); PDF_FN(FPDFBookmark_GetFirstChild); PDF_FN(FPDFPage_CountObjects); PDF_FN(FPDFPage_GetObject);
    PDF_FN(FPDFPageObj_GetType); PDF_FN(FPDFTextObj_GetFont); PDF_FN(FPDFFont_GetBaseFontName); PDF_FN(FPDFFont_GetIsEmbedded);
    PDF_FN(FPDFPage_GetAnnotCount); PDF_FN(FPDFPage_GetAnnot); PDF_FN(FPDFAnnot_GetSubtype); PDF_FN(FPDFPage_CloseAnnot);
#undef PDF_FN
    bool text = false;   // all text/link functions present
};

// One persistent thread owns PDFium. High-priority queue: open/render/close. Low: page sizes.
class PdfEngine {
public:
    static PdfEngine& Get() {
        static PdfEngine* e = new PdfEngine;   // process lifetime (never torn down: ExitProcess)
        return *e;
    }
    void Push(std::function<void()> fn, bool low = false) {
        {
            std::lock_guard<std::mutex> lk(mx_);
            (low ? lo_ : hi_).push_back(std::move(fn));
            if (!started_) {
                started_ = true;
                std::thread([this] { Run(); }).detach();
            }
        }
        cv_.notify_one();
    }
    // Engine thread only.
    bool Ensure(std::wstring& err) {
        const std::wstring dir = PreviewEngineDir();
        if (tried_ && (ok_ || dir == triedIn_)) { err = err_; return ok_; }   // the protected viewer gets the library with the first PDF
        tried_ = true;
        triedIn_ = dir;
        double t0 = NowMs();
        std::wstring dll = dir + L"\\pdfium.dll";
        HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) { err_ = err = Format(L"pdfium.dll not loaded (error %u)", GetLastError()); return false; }
        bool all = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m, name));
            if (!fn) all = false;
        };
#define PDF_GET(name) get(api.name, #name)
        PDF_GET(FPDF_InitLibraryWithConfig); PDF_GET(FPDF_LoadCustomDocument); PDF_GET(FPDF_GetLastError);
        PDF_GET(FPDF_GetPageCount); PDF_GET(FPDF_GetPageSizeByIndexF); PDF_GET(FPDF_LoadPage); PDF_GET(FPDF_ClosePage);
        PDF_GET(FPDF_CloseDocument); PDF_GET(FPDFBitmap_CreateEx); PDF_GET(FPDFBitmap_FillRect); PDF_GET(FPDFBitmap_Destroy);
        PDF_GET(FPDF_RenderPageBitmap); PDF_GET(FPDF_RenderPageBitmap_Start); PDF_GET(FPDF_RenderPage_Continue);
        PDF_GET(FPDF_RenderPage_Close);
        if (!all) { err_ = err = L"pdfium.dll is missing exports"; FreeLibrary(m); return false; }
        PDF_GET(FPDF_PageToDevice); PDF_GET(FPDFText_LoadPage); PDF_GET(FPDFText_ClosePage); PDF_GET(FPDFText_CountChars);
        PDF_GET(FPDFText_GetUnicode); PDF_GET(FPDFText_GetCharBox); PDF_GET(FPDFText_GetText); PDF_GET(FPDFLink_LoadWebLinks);
        PDF_GET(FPDFLink_CountWebLinks); PDF_GET(FPDFLink_GetURL); PDF_GET(FPDFLink_CountRects); PDF_GET(FPDFLink_GetRect);
        PDF_GET(FPDFLink_CloseWebLinks); PDF_GET(FPDFLink_Enumerate); PDF_GET(FPDFLink_GetAnnotRect); PDF_GET(FPDFLink_GetAction);
        PDF_GET(FPDFLink_GetDest); PDF_GET(FPDFAction_GetType); PDF_GET(FPDFAction_GetURIPath); PDF_GET(FPDFAction_GetDest);
        PDF_GET(FPDFDest_GetDestPageIndex); PDF_GET(FPDFDest_GetLocationInPage);
        PDF_GET(FPDFText_FindStart); PDF_GET(FPDFText_FindNext); PDF_GET(FPDFText_GetSchResultIndex);
        PDF_GET(FPDFText_GetSchCount); PDF_GET(FPDFText_FindClose);
        {
            bool keep = all;   // info functions are optional: they must not switch selection / links off
            PDF_GET(FPDF_GetMetaText); PDF_GET(FPDF_GetFileVersion); PDF_GET(FPDF_GetSecurityHandlerRevision);
            PDF_GET(FPDFCatalog_IsTagged);
            PDF_GET(FPDF_GetDocPermissions); PDF_GET(FPDF_GetFormType); PDF_GET(FPDFDoc_GetAttachmentCount); PDF_GET(FPDF_GetSignatureCount);
            PDF_GET(FPDFDoc_GetJavaScriptActionCount); PDF_GET(FPDFBookmark_GetFirstChild); PDF_GET(FPDFPage_CountObjects);
            PDF_GET(FPDFPage_GetObject); PDF_GET(FPDFPageObj_GetType); PDF_GET(FPDFTextObj_GetFont); PDF_GET(FPDFFont_GetBaseFontName);
            PDF_GET(FPDFFont_GetIsEmbedded); PDF_GET(FPDFPage_GetAnnotCount); PDF_GET(FPDFPage_GetAnnot); PDF_GET(FPDFAnnot_GetSubtype);
            PDF_GET(FPDFPage_CloseAnnot);
            all = keep;
        }
#undef PDF_GET
        api.text = all;
        if (!all) Log(L"pdfium: text/link exports missing - selection and links disabled");
        FPDF_LIBRARY_CONFIG cfg{};
        cfg.version = 2;
        api.FPDF_InitLibraryWithConfig(&cfg);
        ok_ = true;
        Log(L"pdfium loaded in %.1f ms", NowMs() - t0);
        return true;
    }
    PdfApi api;

private:
    void Run() {
        SetThreadDescription(GetCurrentThread(), L"pluto-pdfium");
        // Latency-critical (the user is waiting for a page), so stay ahead of background load.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [this] { return !hi_.empty() || !lo_.empty(); });
                auto& q = !hi_.empty() ? hi_ : lo_;
                fn = std::move(q.front());
                q.pop_front();
            }
            try { fn(); } catch (...) { Log(L"pdfium job threw"); }
        }
    }
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> hi_, lo_;
    bool started_ = false;
    bool tried_ = false, ok_ = false;
    std::wstring triedIn_;
    std::wstring err_;
};

// State shared between the previewer (UI thread) and the engine thread.
struct PdfSession {
    IHost* host = nullptr;
    std::weak_ptr<Previewer> owner;
    std::atomic<bool> cancelled{false};
    std::wstring path;
    // engine thread only
    HANDLE file = INVALID_HANDLE_VALUE;
    FPDF_FILEACCESS access{};
    FPDF_DOCUMENT doc = nullptr;
    int pageCount = 0;
    // pages the UI currently wants (page, width px)
    std::mutex mx;
    std::vector<std::pair<int, int>> wanted;
    bool Wanted(int p, int w) {
        std::lock_guard<std::mutex> lk(mx);
        return std::find(wanted.begin(), wanted.end(), std::make_pair(p, w)) != wanted.end();
    }
    // Run fn(previewer) on the UI thread if the previewer is still alive and current.
    template <class T, class F> void ToUi(F fn) {
        std::weak_ptr<Previewer> w = owner;
        host->Post([w, fn]() mutable {
            auto sp = w.lock();
            if (!sp || sp->Cancelled()) return;
            fn(static_cast<T*>(sp.get()));
        });
    }
};

// Without "Create PDF Compatible File" Illustrator writes one page that only says so. Its own small picture says more.
bool NoArtwork(PdfApi& api, FPDF_DOCUMENT doc, const std::wstring& path) {
    if (path.size() < 3 || _wcsicmp(path.c_str() + path.size() - 3, L".ai")) return false;
    FPDF_PAGE pg = api.FPDF_LoadPage(doc, 0);
    if (!pg) return false;
    std::wstring t(400, L'\0');
    if (FPDF_TEXTPAGE tp = api.FPDFText_LoadPage(pg)) {
        api.FPDFText_GetText(tp, 0, int(t.size()) - 1, reinterpret_cast<unsigned short*>(t.data()));
        api.FPDFText_ClosePage(tp);
    }
    api.FPDF_ClosePage(pg);
    for (auto& c : t) if (c == L'\r' || c == L'\n') c = L' ';
    return t.find(L"saved without PDF") != std::wstring::npos;
}

int GetBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size) {
    auto* s = static_cast<PdfSession*>(param);
    OVERLAPPED ov{};
    ov.Offset = pos;
    DWORD got = 0;
    // Synchronous handle: the OVERLAPPED only carries the offset (no seek state to keep).
    if (!ReadFile(s->file, buf, size, &got, &ov)) return 0;
    return got == size ? 1 : 0;
}

struct PauseCtx {
    IFSDK_PAUSE pause;
    PdfSession* s;
    int page, width;
    int calls = 0;
    const std::atomic<bool>* ocrCancel = nullptr;
};
FPDF_BOOL NeedToPause(IFSDK_PAUSE* p) {
    auto* c = reinterpret_cast<PauseCtx*>(p);
    if (c->s->cancelled.load(std::memory_order_relaxed)) return 1;
    if (c->ocrCancel) return c->ocrCancel->load();
    // checking the wanted list takes a lock; every few calls is plenty
    if ((++c->calls & 7) == 0 && !c->s->Wanted(c->page, c->width)) return 1;
    return 0;
}

std::wstring PaperName(float wPt, float hPt) {
    float a = std::min(wPt, hPt), b = std::max(wPt, hPt);
    struct P { const wchar_t* n; float w, h; };
    static const P papers[] = {{L"A4", 595.3f, 841.9f}, {L"Letter", 612, 792}, {L"Legal", 612, 1008}, {L"A3", 841.9f, 1190.6f},
                               {L"A5", 419.5f, 595.3f}, {L"A6", 297.6f, 419.5f}, {L"Tabloid", 792, 1224}, {L"B5", 498.9f, 708.7f},
                               {L"Executive", 522, 756}, {L"A2", 1190.6f, 1683.8f}};
    for (auto& p : papers)
        if (std::fabs(a - p.w) < 4 && std::fabs(b - p.h) < 4) return p.n;
    return Format(L"%.0f × %.0f mm", wPt / 72 * 25.4, hPt / 72 * 25.4);
}

// Text of one page in "page space": points, origin top-left, y down, rotation applied (same
// orientation as the rendered bitmap).
struct PdfLink {
    D2D1_RECT_F r;
    std::wstring uri;      // URI action / web link in the text
    int page = -1;         // GoTo destination
    float x = 0, y = 0;    // destination in the page's own coordinates (PDF user space)
    bool spot = false;     // x, y are set
};
struct PageText {
    std::wstring chars;
    std::vector<D2D1_RECT_F> boxes;   // per char; empty rect = generated (space / line break)
    std::vector<PdfLink> links;
};

constexpr float kMargin = 14.f, kGap = 12.f, kSpine = 10.f;   // kSpine: gap between the two pages of a spread
constexpr double kCacheBytes = 150.0 * 1024 * 1024;
constexpr double kMaxPagePixels = 16.0 * 1024 * 1024;
constexpr int kTextPagesKept = 16;
const int kZoomPresets[] = {50, 75, 100, 125, 150, 200, 300, 400};

class PdfPreviewer final : public Previewer {
public:
    using Previewer::Previewer;
    ~PdfPreviewer() override { Shutdown(); }

    void Open(const FileInfo& f) override {
        file_ = f;
        openT0_ = NowMs();
        session_ = std::make_shared<PdfSession>();
        session_->host = &host;
        session_->owner = weak_from_this();
        session_->path = f.path;
        auto s = session_;
        PdfEngine::Get().Push([s] { OpenJob(s); });
    }

    void Close() override {
        ClearOcr();
        find_.reset();
        pill_.reset();
        ClearTiles();
        Shutdown();
        pages_.clear();
        pages_.shrink_to_fit();
    }

    void OnDeviceLost() override {
        ClearTiles();
        brush_.Reset();
        for (auto& p : pages_) { p.bmp.Reset(); p.bmpW = p.bmpH = 0; p.reqW = 0; }
    }

    void OnResize(const RECT& px) override {
        float s = host.Scale();
        viewW_ = px.right / s;
        viewH_ = px.bottom / s;
        if (pages_.empty()) return;
        if (fitPage_) ApplyFitPage(false);
        else Relayout(true);
        settleAt_ = NowMs() + 120;   // don't re-render at every step of a resize drag
        EnsureTimer();
        host.Invalidate();
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        (void)rc;
        const Theme& th = host.GetTheme();
        if (!brush_) dc->CreateSolidColorBrush(th.text, &brush_);
        float scale = host.Scale();
        UINT32 maxBmp = dc->GetMaximumBitmapSize();
        maxBmp_ = maxBmp ? (int)maxBmp : 16384;
        int a, b;
        VisibleRange(&a, &b);
        ++frame_;
        for (int p = a; p <= b; ++p) {
            Page& pg = pages_[p];
            // upload a finished render
            if (pg.px) {
                ComPtr<ID2D1Bitmap> bmp;
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(pg.pxW, pg.pxH), pg.px->data(), pg.pxW * 4, bp, &bmp))) {
                    pg.bmp = bmp;
                    pg.bmpW = pg.pxW;
                    pg.bmpH = pg.pxH;
                }
                pg.px.reset();
            }
            pg.used = frame_;
            D2D1_POINT_2F o = PageOrigin(p);
            float w = pg.wPt * s_, h = pg.hPt * s_;
            // snap to device pixels so a 1:1 bitmap stays crisp
            float x0 = std::round(o.x * scale) / scale, y0 = std::round(o.y * scale) / scale;
            float x1 = x0 + std::round(w * scale) / scale, y1 = y0 + std::round(h * scale) / scale;
            D2D1_RECT_F r = D2D1::RectF(x0, y0, x1, y1);
            brush_->SetColor(Hex(0x000000, th.dark ? 0.45f : 0.10f));
            dc->FillRectangle(D2D1::RectF(x0 + 1, y0 + 2, x1 + 1, y1 + 2), brush_.Get());
            brush_->SetColor(Hex(0x000000, th.dark ? 0.25f : 0.06f));
            dc->FillRectangle(D2D1::RectF(x0 - 1, y0 - 1, x1 + 1, y1 + 3), brush_.Get());
            if (pg.bmp) {
                dc->DrawBitmap(pg.bmp.Get(), r, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                brush_->SetColor(Hex(th.dark ? 0xE9E9EB : 0xFFFFFF));
                dc->FillRectangle(r, brush_.Get());
                brush_->SetColor(Hex(0x000000, 0.05f));
                float lh = std::max(3.f, 9 * s_), m = std::max(8.f, 56 * s_);
                for (float ly = y0 + m; ly < y1 - m && ly < viewH_; ly += lh * 2.2f) {
                    if (ly < -lh) continue;
                    dc->FillRectangle(D2D1::RectF(x0 + m, ly, x1 - m, ly + lh), brush_.Get());
                }
            }
            if (Tiled(p)) DrawTiles(dc, p, x0, y0, scale);
            DrawMatches(dc, p, o);
            DrawSelection(dc, p, o);
        }
        FinishTiles();
        // scrollbar
        if (docH_ > viewH_ + 1) {
            float len = std::max(28.f, viewH_ * viewH_ / docH_);
            float ty = 4 + (scrollY_ / (docH_ - viewH_)) * (viewH_ - 8 - len);
            vthumb_ = D2D1::RectF(viewW_ - 9, ty, viewW_ - 3, ty + len);
            ui::DrawScrollThumb(dc, brush_.Get(), th, D2D1::RectF(viewW_ - 12, ty, viewW_, ty + len), barHot_ || drag_ == Drag::Bar);
        } else {
            vthumb_ = {};
        }
        UpdateStatus();
        if (NowMs() >= settleAt_) RequestRenders();
    }

    bool WantsKey(UINT vk) override {
        if (!editing_) return find_ && find_->WantsKey(vk);
        return vk == VK_ESCAPE || vk == VK_RETURN || TextField::EditingKey(vk);
    }

    bool OnChar(wchar_t ch) override {
        if (!editing_) return find_ && find_->OnChar(ch);
        bool changed = false;
        bool used = field_.Char(ch, &changed);
        if (pill_) pill_->Invalidate();
        return used;
    }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (pages_.empty()) return false;
        if (editing_) {
            if (vk == VK_ESCAPE) { EndPageEdit(false); return true; }
            if (vk == VK_RETURN) { EndPageEdit(true); return true; }
            bool changed = false;
            bool used = field_.Key(vk, ctrl, shift, host.Window(), &changed);
            if (pill_) pill_->Invalidate();
            if (used) return true;
        }
        if (find_ && find_->IsOpen() && find_->OnKey(vk, ctrl, shift)) return true;
        bool textOk = PdfEngine::Get().api.text;
        if (textOk && keys::Is(L"doc.find", vk, ctrl, shift)) {
            if (find_ && find_->Focused()) find_->Close(); else OpenFind();
            return true;
        }
        bool fnext = keys::Is(L"doc.find_next", vk, ctrl, shift), fprev = keys::Is(L"doc.find_prev", vk, ctrl, shift);
        if (textOk && (fnext || fprev)) {
            if (!find_ || !find_->IsOpen()) OpenFind(); else FindStep(fprev ? -1 : 1);
            return true;
        }
        // Copy only when something is selected; otherwise the host's copy_file fallback runs.
        if (hasSel_ && !(selA_ == selB_) && keys::Is(L"doc.copy", vk, ctrl, shift)) { CopySelection(); return true; }
        if (textOk && keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAllOnPage(CurrentPage()); return true; }
        if (keys::Is(L"doc.goto_page", vk, ctrl, shift) && pages_.size() > 1) { BeginPageEdit(); return true; }
        if (keys::Is(L"doc.two_pages", vk, ctrl, shift) && pages_.size() > 1) { SetTwoPages(!twoPages_, cover_); return true; }
        if (keys::Is(L"doc.page_up", vk, ctrl, shift)) { pendingY_ -= viewH_ * 0.9f; EnsureTimer(); return true; }
        if (keys::Is(L"doc.page_down", vk, ctrl, shift)) { pendingY_ += viewH_ * 0.9f; EnsureTimer(); return true; }
        if (keys::Is(L"doc.top", vk, ctrl, shift)) { pendingY_ = 0; scrollY_ = 0; host.Invalidate(); return true; }
        if (keys::Is(L"doc.bottom", vk, ctrl, shift)) { pendingY_ = 0; scrollY_ = docH_; Clamp(); host.Invalidate(); return true; }
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { ZoomAt(zoom_ * 1.25f, viewW_ / 2, viewH_ / 2); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { ZoomAt(zoom_ / 1.25f, viewW_ / 2, viewH_ / 2); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { FitWidth(); return true; }
        // Fine scrolling with Ctrl+arrows (plain arrows belong to file navigation).
        switch (vk) {
        case VK_UP: if (ctrl) { pendingY_ -= 60; EnsureTimer(); return true; } break;
        case VK_DOWN: if (ctrl) { pendingY_ += 60; EnsureTimer(); return true; } break;
        case VK_LEFT: if (ctrl) { scrollX_ -= 60; Clamp(); host.Invalidate(); return true; } break;
        case VK_RIGHT: if (ctrl) { scrollX_ += 60; Clamp(); host.Invalidate(); return true; } break;
        }
        return false;
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (pages_.empty()) return false;
        switch (msg) {
        case WM_MOUSEWHEEL: {
            float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            UINT keys = GET_KEYSTATE_WPARAM(wp);
            if (keys & MK_CONTROL) { ZoomAt(zoom_ * std::pow(1.12f, d), pt.x, pt.y); return true; }
            if (keys & MK_SHIFT) { scrollX_ -= d * 80; Clamp(); host.Invalidate(); return true; }
            pendingY_ -= d * 110;
            EnsureTimer();
            return true;
        }
        case WM_MOUSEHWHEEL:
            scrollX_ += GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 80;
            Clamp();
            host.Invalidate();
            return true;
        case WM_LBUTTONDOWN: {
            if (editing_) EndPageEdit(false);
            if (find_) find_->SetFocus(false);
            dragPt_ = pt;
            lastPt_ = pt;
            dragY0_ = scrollY_;
            dragX0_ = scrollX_;
            pendingY_ = 0;
            if (const PdfLink* l = LinkAt(pt)) { downLink_ = *l; hasDownLink_ = true; }
            else hasDownLink_ = false;
            if (vthumb_.right > 0 && pt.x >= viewW_ - 14) {
                if (pt.y >= vthumb_.top && pt.y <= vthumb_.bottom) drag_ = Drag::Bar;
                else { pendingY_ += (pt.y < vthumb_.top ? -1 : 1) * viewH_ * 0.9f; EnsureTimer(); }
            } else if (OverText(pt)) {
                SelPos p;
                if (PosAt(pt, &p)) {
                    if (!(GetKeyState(VK_SHIFT) < 0 && hasSel_)) selA_ = p;
                    selB_ = p;
                    hasSel_ = true;
                }
                drag_ = Drag::Select;
            } else {
                drag_ = Drag::Pan;
            }
            host.Invalidate();
            return true;
        }
        case WM_LBUTTONDBLCLK: {
            SelPos p;
            if (!OverText(pt) || !PosAt(pt, &p, true)) return false;   // empty area: host toggles full screen
            SelectWord(p);
            return true;
        }
        case WM_MOUSELEAVE:
            if (barHot_) { barHot_ = false; host.Invalidate(); }
            return false;
        case WM_MOUSEMOVE:
            lastPt_ = pt;
            if (bool hot = vthumb_.right > 0 && pt.x >= viewW_ - 14; hot != barHot_) { barHot_ = hot; host.Invalidate(); }
            if (drag_ == Drag::Pan) {
                scrollY_ = dragY0_ - (pt.y - dragPt_.y);
                scrollX_ = dragX0_ - (pt.x - dragPt_.x);
                Clamp();
                host.Invalidate();
                return true;
            }
            if (drag_ == Drag::Bar) {
                float len = vthumb_.bottom - vthumb_.top, track = viewH_ - 8 - len;
                if (track > 0) scrollY_ = dragY0_ + (pt.y - dragPt_.y) / track * (docH_ - viewH_);
                Clamp();
                host.Invalidate();
                return true;
            }
            if (drag_ == Drag::Select) {
                SelPos p;
                if (PosAt(pt, &p)) selB_ = p;
                if (pt.y < 0 || pt.y > viewH_) EnsureTimer();   // auto-scroll while selecting
                host.Invalidate();
                return true;
            }
            return false;
        case WM_LBUTTONUP:
            if (drag_ != Drag::None) {
                bool moved = std::fabs(pt.x - dragPt_.x) + std::fabs(pt.y - dragPt_.y) > 3;
                Drag was = drag_;
                drag_ = Drag::None;
                if (!moved && was != Drag::Bar) {
                    if (was == Drag::Pan) hasSel_ = false;   // plain click on empty space clears the selection
                    const PdfLink* now = LinkAt(pt);
                    if (hasDownLink_ && now && now->uri == downLink_.uri && now->page == downLink_.page) {
                        PdfLink l = downLink_;
                        hasSel_ = false;
                        hasDownLink_ = false;
                        FollowLink(l);
                    }
                }
                hasDownLink_ = false;
                host.Invalidate();
                return true;
            }
            return false;
        case WM_RBUTTONDOWN: {
            if (editing_) EndPageEdit(false);
            if (find_) find_->SetFocus(false);
            const PdfLink* l = LinkAt(pt);
            ctxLink_ = l ? *l : PdfLink{};
            ctxHasLink_ = l != nullptr;
            ctxPage_ = PageAtPoint(pt);
            return false;   // selection is kept for Copy; the host shows the menu on button-up
        }
        }
        return false;
    }

    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        if (pt.x >= viewW_ - 14) return nullptr;
        if (drag_ == Drag::Pan) return LoadCursor(nullptr, IDC_SIZEALL);
        if (drag_ == Drag::Select) return LoadCursor(nullptr, IDC_IBEAM);
        if (LinkAt(pt)) return LoadCursor(nullptr, IDC_HAND);
        if (OverText(pt)) return LoadCursor(nullptr, IDC_IBEAM);
        return nullptr;
    }

    void OnTimer() override {
        bool active = false;
        if (std::fabs(pendingY_) > 0.5f) {
            float step = pendingY_ * 0.3f;
            if (std::fabs(step) < 1.f) step = std::copysign(std::min(1.f, std::fabs(pendingY_)), pendingY_);
            float y0 = scrollY_;
            scrollY_ += step;
            pendingY_ -= step;
            Clamp();
            if (y0 == scrollY_) pendingY_ = 0; else active = true;
        } else {
            pendingY_ = 0;
        }
        if (drag_ == Drag::Select && (lastPt_.y < 0 || lastPt_.y > viewH_)) {
            float dy = lastPt_.y < 0 ? lastPt_.y : lastPt_.y - viewH_;
            float y0 = scrollY_;
            scrollY_ += std::clamp(dy, -60.f, 60.f) * 0.5f;
            Clamp();
            SelPos p;
            if (PosAt(lastPt_, &p)) selB_ = p;
            if (y0 != scrollY_) active = true;
        }
        if (settleAt_ > 0) {
            if (NowMs() >= settleAt_) settleAt_ = 0;   // zoom/resize settled: Render re-requests
            else active = true;
        }
        if (!active) { host.StopTimer(); timerOn_ = false; }
        host.Invalidate();
    }

    void BuildMenu(Menu& m) override {
        if (pages_.empty()) return;
        if (ctxHasLink_) {
            if (ctxLink_.page >= 0) m.Add(kCmdOpenLink, Format(L"Go to page %d", ctxLink_.page + 1));
            else {
                m.Add(kCmdOpenLink, L"Open link");
                m.Add(kCmdCopyLink, L"Copy link address");
            }
            m.Separator();
        }
#ifdef GLIMPSE_WITH_IMAGE
        m.Add(kCmdPdfOcr, ocrBusy_ ? L"Cancel page OCR" : L"Recognize text on current page");
        if (!ocrText_.empty() && CurrentPage() == ocrPage_) m.Add(kCmdPdfCopyOcr, L"Copy recognised page text");
#endif
        m.Add(kCmdCopy, L"Copy", m.Shortcut(L"doc.copy", hasSel_ && !(selA_ == selB_)), hasSel_ && !(selA_ == selB_));
        m.Add(kCmdSelectAll, L"Select all on page", keys::First(L"doc.select_all").c_str(), PdfEngine::Get().api.text);
        m.Separator();
        m.Add(kCmdFind, L"Find…", keys::First(L"doc.find").c_str(), PdfEngine::Get().api.text);
        m.Separator();
        int cur = CurrentPage(), n = (int)pages_.size();
        bool rows = tops_.size() == pages_.size();
        auto& pages = m.Sub(L"Navigate pages");
        pages.Add(kCmdPdfPrevPage, L"Previous page", nullptr, rows && rowFirst_[cur] > 0);
        pages.Add(kCmdPdfNextPage, L"Next page", nullptr, rows && rowLast_[cur] + 1 < n);
        pages.Add(kCmdPdfGoTo, L"Go to page…", keys::First(L"doc.goto_page").c_str(), n > 1);
        m.Separator();
        auto& layout = m.Sub(L"Page layout");
        layout.Add(kCmdPdfFitWidth, L"Fit width", keys::First(L"zoom_fit").c_str(), true, !fitPage_ && std::fabs(zoom_ - 1.f) < 1e-3f);
        layout.Add(kCmdPdfFitPage, L"Fit page", nullptr, true, fitPage_);
        layout.Add(kCmdPdfTwoPages, L"Two pages", keys::First(L"doc.two_pages").c_str(), n > 1, twoPages_);
        layout.Add(kCmdPdfCover, L"Cover page separately", nullptr, twoPages_ && n > 2, twoPages_ && cover_);
        Menu& z = m.Sub(L"Zoom");
        z.Add(kCmdPdfZoomIn, L"Zoom in", keys::First(L"zoom_in").c_str());
        z.Add(kCmdPdfZoomOut, L"Zoom out", keys::First(L"zoom_out").c_str());
        z.Separator();
        int pct = ActualPercent();
        for (int i = 0; i < (int)std::size(kZoomPresets); ++i)
            z.Radio(kCmdPdfZoomPreset + i, Format(L"%d%%", kZoomPresets[i]), pct == kZoomPresets[i]);
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kCmdOpenLink: if (ctxHasLink_) FollowLink(ctxLink_); break;
        case kCmdCopyLink: if (ctxHasLink_) CopyTextToClipboard(host.Window(), ctxLink_.uri); break;
#ifdef GLIMPSE_WITH_IMAGE
        case kCmdPdfOcr: if (ocrBusy_) { ClearOcr(); statusPage_ = -1; UpdateStatus(); host.InfoChanged(); } else StartPageOcr(); break;
        case kCmdPdfCopyOcr:
            if (ocrPage_ == CurrentPage() && !ocrText_.empty())
                host.SetStatus(CopyTextToClipboard(host.Window(), ocrText_) ? L"Recognised page text copied" : L"Clipboard busy; try Copy again");
            break;
#endif
        case kCmdCopy: CopySelection(); break;
        case kCmdFind: OpenFind(); break;
        case kCmdSelectAll: SelectAllOnPage(ctxPage_ >= 0 ? ctxPage_ : CurrentPage()); break;
        case kCmdPdfPrevPage: StepPage(-1); break;
        case kCmdPdfNextPage: StepPage(1); break;
        case kCmdPdfTwoPages: SetTwoPages(!twoPages_, cover_); break;
        case kCmdPdfCover: SetTwoPages(twoPages_, !cover_); break;
        case kCmdPdfGoTo: BeginPageEdit(); break;
        case kCmdPdfFitWidth: FitWidth(); break;
        case kCmdPdfFitPage: ApplyFitPage(true); break;
        case kCmdPdfZoomIn: ZoomAt(zoom_ * 1.25f, viewW_ / 2, viewH_ / 2); break;
        case kCmdPdfZoomOut: ZoomAt(zoom_ / 1.25f, viewW_ / 2, viewH_ / 2); break;
        default:
            if (id >= kCmdPdfZoomPreset && id < kCmdPdfZoomPreset + std::size(kZoomPresets))
                SetActualPercent(kZoomPresets[id - kCmdPdfZoomPreset]);
        }
        host.Invalidate();
    }

    // ---- engine results (UI thread)
    void OnOpened(int count, float w0, float h0) {
        pages_.assign(count, Page{w0, h0});
        pages_[0].sized = true;
        float s = host.Scale();
        // natural size: page 1 at 100% (72 pt = 96 DIP) plus the margins
        float cw = w0 / 72.f * 96.f + 2 * kMargin, ch = h0 / 72.f * 96.f + 2 * kMargin;
        if (Spread() && !cover_) cw = 2 * w0 / 72.f * 96.f + kSpine + 2 * kMargin;
        host.SetContentSize(int(cw * s + .5f), int(ch * s + .5f));
        RECT r = host.ContentRectPx();
        viewW_ = r.right / s;
        viewH_ = r.bottom / s;
        Relayout(false);
        RequestRenders();
        Log(L"pdf opened: %d pages, %.0fx%.0f pt, %.1f ms", count, w0, h0, NowMs() - openT0_);
    }
    void OnSizes(int from, const std::vector<std::pair<float, float>>& sz) {
        for (size_t k = 0; k < sz.size() && from + k < pages_.size(); ++k) {
            Page& p = pages_[from + k];
            if (p.wPt != sz[k].first || p.hPt != sz[k].second) {
                p.bmp.Reset(); p.bmpW = 0; p.reqW = 0;
                p.text.reset(); p.textReq = false;   // its boxes were made for the other size
            }
            p.wPt = sz[k].first;
            p.hPt = sz[k].second;
            p.sized = true;
        }
        Relayout(true);
        host.Invalidate();
    }
    void OnRendered(int page, int w, int h, std::shared_ptr<std::vector<uint8_t>> px) {
        if (page < 0 || page >= (int)pages_.size()) return;
        Page& p = pages_[page];
        if (p.reqW != w) return;   // stale
        p.px = std::move(px);
        p.pxW = w;
        p.pxH = h;
        p.reqW = 0;
        Evict();
        if (page == 0 && !IsReady()) {
            Log(L"pdf page 1 ready: %.1f ms", NowMs() - openT0_);
            UpdateStatus();
            SetReady();
            CreatePill();
        }
        host.Invalidate();
    }
    void OnSkipped(int page, int w, bool failed) {
        if (page >= 0 && page < (int)pages_.size() && pages_[page].reqW == w) {
            pages_[page].reqW = 0;
            if (failed) pages_[page].failW = w;   // or every frame would ask for it again
        }
        if (page == 0 && !IsReady()) { SetReady(); CreatePill(); }   // render failed: show the placeholder page
        host.Invalidate();
    }
    void OnText(int page, float w, float h, std::shared_ptr<PageText> t) {
        if (page < 0 || page >= (int)pages_.size() || pages_[page].wPt != w || pages_[page].hPt != h) return;
        pages_[page].text = std::move(t);
        pages_[page].textUsed = ++textClock_;
        // keep only a handful of pages' text (16 bytes per character)
        int loaded = 0;
        for (auto& p : pages_) loaded += p.text != nullptr;
        while (loaded > kTextPagesKept) {
            int a, b, victim = -1;
            VisibleRange(&a, &b);
            for (int i = 0; i < (int)pages_.size(); ++i) {
                if (!pages_[i].text || (i >= a && i <= b) || (hasSel_ && i >= std::min(selA_.page, selB_.page) && i <= std::max(selA_.page, selB_.page))) continue;
                if (victim < 0 || pages_[i].textUsed < pages_[victim].textUsed) victim = i;
            }
            if (victim < 0) break;
            pages_[victim].text.reset();
            pages_[victim].textReq = false;
            --loaded;
        }
        host.Invalidate();
    }
    void OnFailed(const std::wstring& why, PreviewIssue issue = PreviewIssue::Unreadable) { host.Fail(why, issue); }
    void OnInfo(std::vector<InfoRow> rows) {
        docInfo_ = std::move(rows);
        for (auto& r : docInfo_) LogDebug(L"  info [Document] %s = %s", r.key.c_str(), r.value.c_str());
        host.InfoChanged();
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (pages_.empty()) return;
        if (!ocrNote_.empty() && ocrPage_ == CurrentPage()) {
            InfoSection o{L"Page text recognition", {{L"Result", ocrNote_}}};
            if (!ocrText_.empty()) o.rows.push_back({L"Text preview", ocrText_.substr(0, 512)});
            out.push_back(std::move(o));
        }
        InfoSection d{L"Document", docInfo_};
        d.rows.push_back({L"Pages", Format(L"%d", (int)pages_.size())});
        const Page& p0 = pages_[0];
        d.rows.push_back({L"Page size", Format(L"%s · %.0f × %.0f pt", PaperName(p0.wPt, p0.hPt).c_str(), p0.wPt, p0.hPt)});
        // Mixed sizes (scans, inserted landscape pages): say so once all sizes are known.
        bool mixed = false;
        for (auto& p : pages_) if (p.sized && (std::fabs(p.wPt - p0.wPt) > 1 || std::fabs(p.hPt - p0.hPt) > 1)) { mixed = true; break; }
        if (mixed) d.rows.push_back({L"Page sizes", L"Mixed"});
        out.push_back(std::move(d));
        // ---- 2.2 advanced
        InfoSection a{L"PDF details", docAdv_, true};
        {
            // Page sizes with their counts (the sizes known so far; all of them once the size job is through).
            std::vector<std::pair<std::wstring, int>> sizes;
            int known = 0;
            for (auto& p : pages_) {
                if (!p.sized && &p != &pages_[0]) continue;
                ++known;
                std::wstring n = PaperName(p.wPt, p.hPt) + (p.wPt > p.hPt + 1 ? L" landscape" : L"");
                auto it = std::find_if(sizes.begin(), sizes.end(), [&](auto& e) { return e.first == n; });
                if (it == sizes.end()) sizes.push_back({n, 1}); else ++it->second;
            }
            std::sort(sizes.begin(), sizes.end(), [](auto& x, auto& y) { return x.second > y.second; });
            std::wstring s;
            for (size_t i = 0; i < sizes.size() && i < 4; ++i) s += (s.empty() ? L"" : L", ") + Format(L"%s × %d", sizes[i].first.c_str(), sizes[i].second);
            if (sizes.size() > 4) s += Format(L", %zu other sizes", sizes.size() - 4);
            if (!s.empty()) a.rows.push_back({L"Page sizes", s + (known < (int)pages_.size() ? Format(L" (%d pages measured)", known) : L"")});
        }
        if (!a.rows.empty()) out.push_back(std::move(a));
        if (!fontsReq_ && session_ && host.InfoShown()) {
            fontsReq_ = true;
            auto s = session_;
            PdfEngine::Get().Push([s] { FontsJob(s); }, true);
        }
        if (!fonts_.rows.empty()) out.push_back(fonts_);
        else if (fontsReq_) out.push_back({L"Fonts and fields", {{L"Fonts", L"Reading…"}}, true});
    }
    void OnFonts(InfoSection s) {
        fonts_ = std::move(s);
        host.InfoChanged();
    }

private:
    struct Clip {
        int page = 0, fullW = 0, fullH = 0;
        int x = 0, y = 0, w = 0, h = 0;   // page pixels, excluding the gutter
        std::shared_ptr<std::atomic<bool>> stop;
    };
    struct Tile {
        Clip clip;
        uint64_t seen = 0;
        double distance = 0;
        bool queued = false;
        ComPtr<ID2D1Bitmap> bmp;
        std::shared_ptr<std::vector<uint8_t>> pixels;
    };
    static constexpr int kTile = 768, kBleed = 2;
    std::vector<Tile> tiles_;
    int inFlight_ = 0;
    bool wholePages_ = false;   // device or rendering failure: return to the old path

    struct Page {
        float wPt = 612, hPt = 792;
        bool sized = false;
        ComPtr<ID2D1Bitmap> bmp;
        int bmpW = 0, bmpH = 0;
        std::shared_ptr<std::vector<uint8_t>> px;   // finished render waiting for upload
        int pxW = 0, pxH = 0;
        int reqW = 0;                               // width of the outstanding request
        int failW = 0;                              // width that could not be rendered
        uint64_t used = 0;
        std::shared_ptr<PageText> text;             // characters + links (visible pages)
        bool textReq = false;
        uint64_t textUsed = 0;
    };
    enum class Drag { None, Pan, Bar, Select };
    struct SelPos {
        int page = 0, idx = 0;   // caret before char idx
        bool operator<(const SelPos& o) const { return page < o.page || (page == o.page && idx < o.idx); }
        bool operator==(const SelPos& o) const { return page == o.page && idx == o.idx; }
    };

    // ---- engine jobs (engine thread)
    static void OpenJob(std::shared_ptr<PdfSession> s) {
        if (s->cancelled) return;
        auto& eng = PdfEngine::Get();
        std::wstring err;
        if (!eng.Ensure(err)) { s->ToUi<PdfPreviewer>([err](PdfPreviewer* p) { p->OnFailed(err, PreviewIssue::EngineUnavailable); }); return; }
        auto& api = eng.api;
        s->file = CreateFileW(s->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        LARGE_INTEGER sz{};
        if (s->file == INVALID_HANDLE_VALUE || !GetFileSizeEx(s->file, &sz) || sz.QuadPart <= 0 || sz.QuadPart >= 0xFFFFFFFFll) {
            std::wstring why = s->file == INVALID_HANDLE_VALUE ? Format(L"pdf: cannot open (error %u)", GetLastError())
                                                               : std::wstring(L"pdf: empty or larger than 4 GB");
            s->ToUi<PdfPreviewer>([why](PdfPreviewer* p) { p->OnFailed(why); });
            return;
        }
        s->access.m_FileLen = (unsigned long)sz.QuadPart;
        s->access.m_GetBlock = GetBlock;
        s->access.m_Param = s.get();
        s->doc = api.FPDF_LoadCustomDocument(&s->access, nullptr);
        if (!s->doc) {
            unsigned long e = api.FPDF_GetLastError();
            std::wstring why = e == FPDF_ERR_PASSWORD ? L"pdf: password-protected"
                             : e == FPDF_ERR_SECURITY ? L"pdf: unsupported security scheme"
                             : e == FPDF_ERR_FORMAT   ? L"pdf: not a PDF or damaged"
                                                      : Format(L"pdf: cannot load (error %lu)", e);
            auto issue = e == FPDF_ERR_PASSWORD ? PreviewIssue::Password
                       : e == FPDF_ERR_SECURITY ? PreviewIssue::UnsupportedSecurity
                       : e == FPDF_ERR_FORMAT ? PreviewIssue::Damaged : PreviewIssue::Unreadable;
            s->ToUi<PdfPreviewer>([why, issue](PdfPreviewer* p) { p->OnFailed(why, issue); });
            return;
        }
        s->pageCount = api.FPDF_GetPageCount(s->doc);
        FS_SIZEF s0{};
        if (s->pageCount <= 0 || !api.FPDF_GetPageSizeByIndexF(s->doc, 0, &s0) || s0.width <= 0 || s0.height <= 0) {
            s->ToUi<PdfPreviewer>([](PdfPreviewer* p) { p->OnFailed(L"pdf: no pages", PreviewIssue::Damaged); });
            return;
        }
        if (NoArtwork(api, s->doc, s->path)) {
            s->ToUi<PdfPreviewer>([](PdfPreviewer* p) { p->OnFailed(L"pdf: Illustrator file saved without PDF data", PreviewIssue::None); });
            return;
        }
        int count = s->pageCount;
        s->ToUi<PdfPreviewer>([count, s0](PdfPreviewer* p) { p->OnOpened(count, s0.width, s0.height); });
        PdfEngine::Get().Push([s] { InfoJob(s); }, true);
        if (count > 1) PdfEngine::Get().Push([s] { SizesJob(s, 1); }, true);
    }

    // Document properties for the info panel (cheap: the trailer's Info dictionary + header).
    static void InfoJob(std::shared_ptr<PdfSession> s) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        auto info = std::make_shared<std::vector<InfoRow>>();
        auto meta = [&](const char* tag) -> std::wstring {
            if (!api.FPDF_GetMetaText) return L"";
            unsigned long n = api.FPDF_GetMetaText(s->doc, tag, nullptr, 0);   // bytes, UTF-16LE incl. terminator
            if (n <= 2 || n > (1u << 20)) return L"";
            std::wstring w(n / 2, L'\0');
            api.FPDF_GetMetaText(s->doc, tag, w.data(), n);
            while (!w.empty() && (w.back() == 0 || iswspace(w.back()))) w.pop_back();
            return w;
        };
        // "D:20240131120000+01'00'" -> "2024-01-31 12:00:00 +01:00"
        auto date = [](std::wstring d) {
            if (d.rfind(L"D:", 0) == 0) d = d.substr(2);
            if (d.size() < 8 || !iswdigit(d[0])) return d;
            std::wstring o = d.substr(0, 4) + L"-" + d.substr(4, 2) + L"-" + d.substr(6, 2);
            if (d.size() >= 12) o += L" " + d.substr(8, 2) + L":" + d.substr(10, 2);
            if (d.size() >= 14 && iswdigit(d[12])) o += L":" + d.substr(12, 2);
            size_t z = d.find_first_of(L"Z+-", 8);
            if (z != std::wstring::npos) {
                if (d[z] == L'Z') o += L" UTC";
                else if (z + 3 <= d.size()) {
                    std::wstring tz = d.substr(z, 3);
                    size_t m = d.find_first_of(L"0123456789", z + 3);
                    o += L" " + tz + L":" + (m != std::wstring::npos && m + 2 <= d.size() ? d.substr(m, 2) : L"00");
                }
            }
            return o;
        };
        for (auto [tag, key] : {std::pair{"Title", L"Title"}, {"Author", L"Author"}, {"Subject", L"Subject"},
                                {"Keywords", L"Keywords"}, {"Creator", L"Creator"}, {"Producer", L"Producer"}}) {
            std::wstring v = meta(tag);
            if (!v.empty()) info->push_back({key, v});
        }
        std::wstring c = meta("CreationDate"), m = meta("ModDate");
        if (!c.empty()) info->push_back({L"Created", date(c)});
        if (!m.empty()) info->push_back({L"Modified", date(m)});
        int ver = 0;
        if (api.FPDF_GetFileVersion && api.FPDF_GetFileVersion(s->doc, &ver) && ver > 0)
            info->push_back({L"PDF version", Format(L"%d.%d", ver / 10, ver % 10)});
        if (api.FPDF_GetSecurityHandlerRevision) {
            int rev = api.FPDF_GetSecurityHandlerRevision(s->doc);
            info->push_back({L"Encrypted", rev < 0 ? std::wstring(L"No") : Format(L"Yes (standard security, revision %d)", rev)});
        }
        if (api.FPDFCatalog_IsTagged) info->push_back({L"Tagged (accessible)", api.FPDFCatalog_IsTagged(s->doc) ? L"Yes" : L"No"});
        // ---- 2.2 advanced (cheap: catalog / trailer facts and the first kilobyte of the file)
        auto adv = std::make_shared<std::vector<InfoRow>>();
        {
            char head[1024] = {};
            DWORD got = 0;
            OVERLAPPED ov{};
            ReadFile(s->file, head, sizeof head - 1, &got, &ov);
            bool lin = std::string_view(head, got).find("/Linearized") != std::string_view::npos;
            adv->push_back({L"Linearized (fast web view)", lin ? L"Yes" : L"No"});
        }
        if (api.FPDF_GetSecurityHandlerRevision && api.FPDF_GetSecurityHandlerRevision(s->doc) >= 0 && api.FPDF_GetDocPermissions) {
            unsigned long p = api.FPDF_GetDocPermissions(s->doc);
            std::wstring no;
            if (!(p & (1 << 2))) no += L"print, ";
            if (!(p & (1 << 3))) no += L"change, ";
            if (!(p & (1 << 4))) no += L"copy text, ";
            if (!(p & (1 << 5))) no += L"annotate, ";
            if (!(p & (1 << 8))) no += L"fill forms, ";
            if (no.size() > 2) no.resize(no.size() - 2);
            adv->push_back({L"Permissions", no.empty() ? L"Everything allowed" : L"Not allowed: " + no});
        }
        if (api.FPDF_GetFormType) {
            int ft = api.FPDF_GetFormType(s->doc);
            adv->push_back({L"Form", ft == FORMTYPE_ACRO_FORM ? L"AcroForm" : ft == FORMTYPE_XFA_FULL ? L"XFA (full)"
                                     : ft == FORMTYPE_XFA_FOREGROUND ? L"AcroForm + XFA" : L"None"});
        }
        if (api.FPDFDoc_GetAttachmentCount) adv->push_back({L"Attachments", Format(L"%d", std::max(0, api.FPDFDoc_GetAttachmentCount(s->doc)))});
        if (api.FPDF_GetSignatureCount) adv->push_back({L"Signatures", Format(L"%d", std::max(0, api.FPDF_GetSignatureCount(s->doc)))});
        if (api.FPDFDoc_GetJavaScriptActionCount) {
            int js = api.FPDFDoc_GetJavaScriptActionCount(s->doc);
            adv->push_back({L"JavaScript", js > 0 ? Format(L"%d document scripts", js) : L"None"});
        }
        if (api.FPDFBookmark_GetFirstChild) adv->push_back({L"Bookmarks", api.FPDFBookmark_GetFirstChild(s->doc, nullptr) ? L"Yes" : L"None"});
        s->ToUi<PdfPreviewer>([info, adv](PdfPreviewer* p) { p->docAdv_ = std::move(*adv); p->OnInfo(std::move(*info)); });
    }

    // 2.2 advanced, lazy (the info panel is open): fonts and form fields of the first pages.
    static void FontsJob(std::shared_ptr<PdfSession> s) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        auto res = std::make_shared<InfoSection>(InfoSection{L"Fonts and fields", {}, true});
        if (!api.FPDFPage_CountObjects || !api.FPDFPage_GetObject || !api.FPDFPageObj_GetType || !api.FPDFTextObj_GetFont ||
            !api.FPDFFont_GetBaseFontName || !api.FPDFFont_GetIsEmbedded) {
            res->rows.push_back({L"Fonts", L"Not available with this PDFium"});
            s->ToUi<PdfPreviewer>([res](PdfPreviewer* p) { p->OnFonts(std::move(*res)); });
            return;
        }
        double t0 = NowMs();
        std::map<std::string, bool> fonts;   // base name -> embedded
        int pages = 0, fields = 0;
        for (int i = 0; i < s->pageCount && i < 50 && NowMs() - t0 < 1500 && !s->cancelled; ++i) {
            FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, i);
            if (!pg) continue;
            ++pages;
            int n = api.FPDFPage_CountObjects(pg);
            for (int k = 0; k < n && k < 20000; ++k) {
                FPDF_PAGEOBJECT o = api.FPDFPage_GetObject(pg, k);
                if (!o || api.FPDFPageObj_GetType(o) != FPDF_PAGEOBJ_TEXT) continue;
                FPDF_FONT f = api.FPDFTextObj_GetFont(o);
                if (!f) continue;
                char name[256] = {};
                size_t len = api.FPDFFont_GetBaseFontName(f, name, sizeof name);
                if (len <= 1) continue;
                fonts[std::string(name, strnlen(name, sizeof name))] = api.FPDFFont_GetIsEmbedded(f) != 0;
            }
            if (api.FPDFPage_GetAnnotCount && api.FPDFPage_GetAnnot && api.FPDFAnnot_GetSubtype && api.FPDFPage_CloseAnnot) {
                int na = api.FPDFPage_GetAnnotCount(pg);
                for (int a = 0; a < na && a < 5000; ++a)
                    if (FPDF_ANNOTATION an = api.FPDFPage_GetAnnot(pg, a)) {
                        if (api.FPDFAnnot_GetSubtype(an) == FPDF_ANNOT_WIDGET) ++fields;
                        api.FPDFPage_CloseAnnot(an);
                    }
            }
            api.FPDF_ClosePage(pg);
        }
        int embedded = 0, subset = 0;
        for (auto& [n, e] : fonts) {
            embedded += e;
            subset += n.size() > 7 && n[6] == '+';   // "ABCDEF+Name": a subset
        }
        res->rows.push_back({L"Fonts", Format(L"%zu (%d embedded, %d subset, %zu not embedded)", fonts.size(), embedded, subset, fonts.size() - embedded)});
        int listed = 0;
        for (auto& [n, e] : fonts) {
            if (++listed > 25) { res->rows.push_back({L"…", Format(L"%zu more", fonts.size() - 25)}); break; }
            std::string shown = n.size() > 7 && n[6] == '+' ? n.substr(7) : n;
            res->rows.push_back({L"Font", Utf8ToWide(shown.c_str()) + (e ? (n.size() > 7 && n[6] == '+' ? L" · embedded subset" : L" · embedded") : L" · not embedded")});
        }
        res->rows.push_back({L"Form fields", Format(L"%d", fields)});
        res->rows.push_back({L"Scanned", pages < s->pageCount ? Format(L"The first %d of %d pages", pages, s->pageCount) : Format(L"All %d pages", pages)});
        s->ToUi<PdfPreviewer>([res](PdfPreviewer* p) { p->OnFonts(std::move(*res)); });
    }

    static void SizesJob(std::shared_ptr<PdfSession> s, int from) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        int to = std::min(s->pageCount, from + 64);
        std::vector<std::pair<float, float>> sz;
        sz.reserve(to - from);
        for (int i = from; i < to; ++i) {
            FS_SIZEF f{};
            if (!api.FPDF_GetPageSizeByIndexF(s->doc, i, &f) || f.width <= 0 || f.height <= 0) f = {612, 792};
            sz.push_back({f.width, f.height});
        }
        s->ToUi<PdfPreviewer>([from, sz](PdfPreviewer* p) { p->OnSizes(from, sz); });
        if (to < s->pageCount) PdfEngine::Get().Push([s, to] { SizesJob(s, to); }, true);
    }

    using OcrToken = std::shared_ptr<std::atomic<bool>>;
    OcrToken ocrCancel_;
    int ocrPage_ = -1;
    bool ocrBusy_ = false;
    std::wstring ocrText_, ocrNote_;
    void ClearOcr() {
        if (ocrCancel_) *ocrCancel_ = true;
        ocrCancel_.reset();
        ocrPage_ = -1; ocrBusy_ = false;
        ocrText_.clear(); ocrNote_.clear();
    }
#ifdef GLIMPSE_WITH_IMAGE
    void StartPageOcr() {
        ClearOcr();
        if (!session_ || pages_.empty()) return;
        int page = CurrentPage();
        const auto& pg = pages_[page];
        if (!pg.sized || !(pg.wPt > 0 && pg.hPt > 0)) { host.SetStatus(L"Page size is loading; try again"); return; }
        double k = std::min(2.5, 2048.0 / std::max(pg.wPt, pg.hPt));
        int w = std::max(1, int(std::lround(pg.wPt * k))), h = std::max(1, int(std::lround(pg.hPt * k)));
        ocrPage_ = page; ocrBusy_ = true;
        ocrNote_ = Format(L"Recognizing page %d...", page + 1);
        host.SetStatus(ocrNote_); host.InfoChanged();
        ocrCancel_ = std::make_shared<std::atomic<bool>>(false);
        PdfEngine::Get().Push([s = session_, page, w, h, token = ocrCancel_] { RenderJob(s,page,w,h,token); });
    }
    void FinishOcr(const OcrToken& token, std::wstring note, std::wstring text = {}) {
        if (*token || token != ocrCancel_ || ocrPage_ != CurrentPage()) return;
        ocrBusy_ = false; ocrNote_ = std::move(note); ocrText_ = std::move(text);
        host.SetStatus(ocrNote_); host.InfoChanged();
    }
    void Recognize(const OcrToken& token, int w, int h, std::shared_ptr<std::vector<uint8_t>> pixels) {
        if (*token) return;
        auto text = std::make_shared<std::wstring>(), note = std::make_shared<std::wstring>();
        ComPtr<IWICImagingFactory> factory = host.WIC();
        Async([factory, pixels, token, text, note, w, h] {
            if (*token) return;
            ComPtr<IWICBitmap> bmp;
            if (!factory || FAILED(factory->CreateBitmapFromMemory(w,h,GUID_WICPixelFormat32bppBGR,w*4,
                    UINT(pixels->size()),pixels->data(),&bmp))) { *note = L"Could not read page pixels"; return; }
            std::vector<img::OcrWord> words;
            if (!img::ReadText(factory.Get(),bmp.Get(),0,w,h,[token] { return token->load(); },words,*note,2048)) return;
            *text = img::OcrText(words,0,words.size());
            // Scans are often fed in sideways. Windows OCR handles a slight skew, not a quarter turn: try both turns.
            for (int rot : {1, 3}) {
                if (!text->empty() || *token) break;
                words.clear();
                std::wstring ignored;
                if (img::ReadText(factory.Get(),bmp.Get(),rot,h,w,[token] { return token->load(); },words,ignored,2048))
                    *text = img::OcrText(words,0,words.size());
            }
            if (text->empty()) *note = L"No readable text found on this page";
            else {
                bool clipped = text->size() > 65536;
                if (clipped) {
                    text->resize(65536);
                    if (text->back() >= 0xD800 && text->back() <= 0xDBFF) text->pop_back();
                }
                *note = clipped ? L"Partial OCR result (text limit). Review before copying." :
                                  L"Page text recognised. Review in Info; OCR may miss or misread words.";
            }
        }, [this,token,text,note] { FinishOcr(token,std::move(*note),std::move(*text)); });
    }
#endif
    static void RenderJob(std::shared_ptr<PdfSession> s, int page, int w, int h, OcrToken token = {}, Clip clip = {}) {
        auto skip = [&](bool failed) {
            if (clip.stop) {
                s->ToUi<PdfPreviewer>([clip, failed](PdfPreviewer* p) { p->OnTile(clip, {}, failed); });
                return;
            }
#ifdef GLIMPSE_WITH_IMAGE
            if (token) { s->ToUi<PdfPreviewer>([token](PdfPreviewer* p) { p->FinishOcr(token,L"Could not render this page for OCR"); }); return; }
#endif
            s->ToUi<PdfPreviewer>([page, w, failed](PdfPreviewer* p) { p->OnSkipped(page, w, failed); }); };
        if (s->cancelled || !s->doc) return;
        auto wanted = [&] { return clip.stop ? !clip.stop->load() : token ? !token->load() : s->Wanted(page,w); };
        if (!wanted()) { skip(false); return; }
        auto& api = PdfEngine::Get().api;
#ifdef GLIMPSE_WITH_IMAGE
        if (token && (!api.FPDF_GetDocPermissions || !(api.FPDF_GetDocPermissions(s->doc) & (1u << 4)))) {
            s->ToUi<PdfPreviewer>([token](PdfPreviewer* p) { p->FinishOcr(token,L"Text copying is unavailable for this PDF"); });
            return;
        }
#endif
        double t0 = NowMs();
        FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, page);
        if (!pg) { Log(L"pdf page %d could not be loaded", page + 1); skip(true); return; }
        std::shared_ptr<std::vector<uint8_t>> px;
        try { px = std::make_shared<std::vector<uint8_t>>(size_t(w) * h * 4); } catch (...) { api.FPDF_ClosePage(pg); skip(true); return; }
        FPDF_BITMAP bmp = api.FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, px->data(), w * 4);
        if (!bmp) { api.FPDF_ClosePage(pg); skip(true); return; }
        api.FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
        PauseCtx ctx{{1, NeedToPause, nullptr}, s.get(), page, w, 0, clip.stop ? clip.stop.get() : token.get()};
        const bool tile = bool(clip.stop);
        int r = api.FPDF_RenderPageBitmap_Start(bmp, pg, tile ? kBleed - clip.x : 0, tile ? kBleed - clip.y : 0,
            tile ? clip.fullW : w, tile ? clip.fullH : h, 0, FPDF_ANNOT | FPDF_LCD_TEXT, &ctx.pause);
        bool aborted = false;
        while (r == FPDF_RENDER_TOBECONTINUED) {
            if (s->cancelled || !wanted()) { aborted = true; break; }
            r = api.FPDF_RenderPage_Continue(pg, &ctx.pause);
        }
        api.FPDF_RenderPage_Close(pg);
        api.FPDFBitmap_Destroy(bmp);
        api.FPDF_ClosePage(pg);
        if (aborted || r == FPDF_RENDER_FAILED) { if (!s->cancelled) skip(!aborted); return; }
#ifdef GLIMPSE_WITH_IMAGE
        if (token) {
            s->ToUi<PdfPreviewer>([token,w,h,px](PdfPreviewer* p) { p->Recognize(token,w,h,px); });
            return;
        }
#endif
        if (clip.stop) {
            if (GetEnvironmentVariableW(L"PLUTO_TEST_PDF_TILES", nullptr, 0))
                Out(L"tile page=%d x=%d y=%d size=%dx%d of %dx%d", page+1, clip.x, clip.y, clip.w, clip.h, clip.fullW, clip.fullH);
            LogDebug(L"pdf tile page=%d x=%d y=%d size=%dx%d of %dx%d ms=%.1f", page+1, clip.x, clip.y, clip.w, clip.h, clip.fullW, clip.fullH, NowMs()-t0);
            s->ToUi<PdfPreviewer>([clip, px](PdfPreviewer* p) { p->OnTile(clip, px, false); });
            return;
        }
        Log(L"pdf page %d rendered %dx%d in %.1f ms", page + 1, w, h, NowMs() - t0);
        s->ToUi<PdfPreviewer>([page, w, h, px](PdfPreviewer* p) { p->OnRendered(page, w, h, px); });
    }

    // Characters, their boxes and the links of one page, converted to page space.
    static void TextJob(std::shared_ptr<PdfSession> s, int page, float wPt, float hPt) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        auto t = std::make_shared<PageText>();
        FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, page);
        if (pg) {
            double t0 = NowMs();
            // FPDF_PageToDevice with a device of (8 x page size) maps PDF user space to our
            // top-left/y-down page space in 1/8 pt, rotation included.
            const int K = 8, sx = std::max(1, int(wPt * K + .5f)), sy = std::max(1, int(hPt * K + .5f));
            auto map = [&](double l, double tp, double r, double b) {
                int x0, y0, x1, y1;
                api.FPDF_PageToDevice(pg, 0, 0, sx, sy, 0, l, tp, &x0, &y0);
                api.FPDF_PageToDevice(pg, 0, 0, sx, sy, 0, r, b, &x1, &y1);
                return D2D1::RectF(std::min(x0, x1) / float(K), std::min(y0, y1) / float(K), std::max(x0, x1) / float(K),
                                   std::max(y0, y1) / float(K));
            };
            FPDF_TEXTPAGE tp = api.FPDFText_LoadPage(pg);
            if (tp) {
                int n = std::min(api.FPDFText_CountChars(tp), 400000);
                t->chars.resize(std::max(n, 0));
                t->boxes.resize(std::max(n, 0));
                for (int i = 0; i < n; ++i) {
                    unsigned int u = api.FPDFText_GetUnicode(tp, i);
                    t->chars[i] = u > 0xFFFF ? 0xFFFD : (wchar_t)u;
                    double l = 0, r = 0, b = 0, tt = 0;
                    if (api.FPDFText_GetCharBox(tp, i, &l, &r, &b, &tt) && r > l && tt > b) t->boxes[i] = map(l, tt, r, b);
                    else t->boxes[i] = D2D1::RectF(0, 0, 0, 0);
                }
                // URLs written as plain text
                if (FPDF_PAGELINK wl = api.FPDFLink_LoadWebLinks(tp)) {
                    int c = api.FPDFLink_CountWebLinks(wl);
                    for (int i = 0; i < c && i < 500; ++i) {
                        int len = api.FPDFLink_GetURL(wl, i, nullptr, 0);
                        if (len <= 1) continue;
                        std::vector<unsigned short> buf(len);
                        api.FPDFLink_GetURL(wl, i, buf.data(), len);
                        std::wstring url(buf.begin(), buf.end() - 1);
                        int rc = api.FPDFLink_CountRects(wl, i);
                        for (int k = 0; k < rc; ++k) {
                            double l, tt, r, b;
                            if (api.FPDFLink_GetRect(wl, i, k, &l, &tt, &r, &b)) t->links.push_back({map(l, tt, r, b), url});
                        }
                    }
                    api.FPDFLink_CloseWebLinks(wl);
                }
                api.FPDFText_ClosePage(tp);
            }
            // link annotations (they win over web links: checked first)
            std::vector<PdfLink> annots;
            int pos = 0;
            FPDF_LINK link = nullptr;
            while (annots.size() < 2000 && api.FPDFLink_Enumerate(pg, &pos, &link)) {
                FS_RECTF rc{};
                if (!api.FPDFLink_GetAnnotRect(link, &rc)) continue;
                PdfLink pl{map(rc.left, rc.top, rc.right, rc.bottom)};
                FPDF_DEST dest = api.FPDFLink_GetDest(s->doc, link);
                if (FPDF_ACTION act = api.FPDFLink_GetAction(link)) {
                    unsigned long type = api.FPDFAction_GetType(act);
                    if (type == PDFACTION_URI) {
                        unsigned long len = api.FPDFAction_GetURIPath(s->doc, act, nullptr, 0);
                        if (len > 1 && len < 8192) {
                            std::string buf(len, '\0');
                            api.FPDFAction_GetURIPath(s->doc, act, buf.data(), len);
                            buf.resize(strlen(buf.c_str()));
                            pl.uri = std::wstring(buf.begin(), buf.end());   // 7-bit ASCII per the spec
                        }
                    } else if (type == PDFACTION_GOTO) {
                        dest = api.FPDFAction_GetDest(s->doc, act);
                    }
                }
                if (dest) {
                    pl.page = api.FPDFDest_GetDestPageIndex(s->doc, dest);
                    FPDF_BOOL hx = 0, hy = 0, hz = 0;
                    FS_FLOAT x = 0, y = 0, z = 0;
                    if (api.FPDFDest_GetLocationInPage(dest, &hx, &hy, &hz, &x, &y, &z) && hy) {
                        pl.x = hx ? x : 0; pl.y = y;
                        pl.spot = true;
                    }
                }
                if (!pl.uri.empty() || pl.page >= 0) annots.push_back(std::move(pl));
            }
            t->links.insert(t->links.begin(), annots.begin(), annots.end());
            api.FPDF_ClosePage(pg);
            Log(L"pdf page %d text: %zu chars, %zu links in %.1f ms", page + 1, t->chars.size(), t->links.size(), NowMs() - t0);
        }
        s->ToUi<PdfPreviewer>([page, wPt, hPt, t](PdfPreviewer* p) { p->OnText(page, wPt, hPt, t); });
    }

    // Where a link leads: only the page itself knows its rotation and crop.
    static void LinkJob(std::shared_ptr<PdfSession> s, int page, float x, float y) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        float top = -1;
        FS_SIZEF sz{};
        if (api.FPDF_GetPageSizeByIndexF(s->doc, page, &sz))
            if (FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, page)) {
                int dx = 0, dy = 0;
                if (api.FPDF_PageToDevice(pg, 0, 0, std::max(1, int(sz.width)), std::max(1, int(sz.height)), 0, x, y, &dx, &dy)) top = std::clamp(float(dy), 0.f, sz.height);
                api.FPDF_ClosePage(pg);
            }
        s->ToUi<PdfPreviewer>([page, top](PdfPreviewer* p) { p->GoToPage(page, top); });
    }

    // Selected text straight from PDFium (pages in the middle of a long selection may not be loaded on our side).
    static void CopyJob(std::shared_ptr<PdfSession> s, SelPos a, SelPos b, HWND owner) {
        if (s->cancelled || !s->doc) return;
        auto& api = PdfEngine::Get().api;
        std::wstring out;
        for (int p = a.page; p <= b.page && out.size() < (64u << 20); ++p) {
            FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, p);
            if (!pg) continue;
            if (FPDF_TEXTPAGE tp = api.FPDFText_LoadPage(pg)) {
                int n = api.FPDFText_CountChars(tp);
                int s0 = p == a.page ? std::min(a.idx, n) : 0, s1 = p == b.page ? std::min(b.idx, n) : n;
                if (s1 > s0) {
                    std::vector<unsigned short> buf(size_t(s1 - s0) + 1);
                    int got = api.FPDFText_GetText(tp, s0, s1 - s0, buf.data());
                    if (got > 0) out.append(buf.begin(), buf.begin() + (got - 1));
                }
                api.FPDFText_ClosePage(tp);
            }
            api.FPDF_ClosePage(pg);
            if (p < b.page && !out.empty() && out.back() != L'\n') out += L"\r\n";
        }
        out.erase(std::remove(out.begin(), out.end(), L'\0'), out.end());
        s->ToUi<PdfPreviewer>([out, owner](PdfPreviewer* p) {
            (void)p;
            CopyTextToClipboard(owner, out);
            Log(L"pdf: copied %zu characters", out.size());
        });
    }

    // Find: PDFium's own search (handles hyphenation/ligatures), a few pages per job so renders interleave.
    static void FindJob(std::shared_ptr<PdfSession> s, std::shared_ptr<std::atomic<uint64_t>> live, uint64_t gen,
                        std::wstring q, bool matchCase, int from) {
        if (s->cancelled || !s->doc || live->load() != gen) return;
        auto& api = PdfEngine::Get().api;
        int to = std::min(s->pageCount, from + 8);
        std::vector<FindMatch> out;
        for (int p = from; p < to && live->load() == gen; ++p) {
            FPDF_PAGE pg = api.FPDF_LoadPage(s->doc, p);
            if (!pg) continue;
            if (FPDF_TEXTPAGE tp = api.FPDFText_LoadPage(pg)) {
                FPDF_SCHHANDLE h = api.FPDFText_FindStart(tp, reinterpret_cast<FPDF_WIDESTRING>(q.c_str()),
                                                          matchCase ? FPDF_MATCHCASE : 0, 0);
                if (h) {
                    while (out.size() < kMaxMatches && api.FPDFText_FindNext(h))
                        out.push_back({p, (uint32_t)api.FPDFText_GetSchResultIndex(h), (uint32_t)api.FPDFText_GetSchCount(h)});
                    api.FPDFText_FindClose(h);
                }
                api.FPDFText_ClosePage(tp);
            }
            api.FPDF_ClosePage(pg);
        }
        bool done = to >= s->pageCount;
        s->ToUi<PdfPreviewer>([gen, out, done](PdfPreviewer* p) { p->OnFindBatch(gen, out, done); });
        if (!done) PdfEngine::Get().Push([s, live, gen, q, matchCase, to] { FindJob(s, live, gen, q, matchCase, to); }, true);
    }

    static void CloseJob(std::shared_ptr<PdfSession> s) {
        if (s->doc) {
            PdfEngine::Get().api.FPDF_CloseDocument(s->doc);
            s->doc = nullptr;
        }
        if (s->file != INVALID_HANDLE_VALUE) { CloseHandle(s->file); s->file = INVALID_HANDLE_VALUE; }
    }

    // ---- UI helpers
    void Shutdown() {
        if (!session_) return;
        session_->cancelled = true;
        auto s = session_;
        PdfEngine::Get().Push([s] { CloseJob(s); });
        session_.reset();
    }

    void EnsureTimer() {
        if (!timerOn_) { host.StartTimer(15); timerOn_ = true; }
    }

public:
    int Place() override { return pages_.empty() || tops_.size() != pages_.size() ? -1 : CurrentPage(); }
    void GoToPlace(int p) override { GoToPage(p); }
    std::vector<double> SaveView() override {
        if (pages_.empty() || tops_.size() != pages_.size()) return {};
        const int p = PageAt(scrollY_);
        return {double(p), (scrollY_ - tops_[p]) / std::max(1.f, rowH_[p] + kGap), scrollX_, zoom_, fitPage_ ? 1.0 : 0.0};
    }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 5 || pages_.empty() || viewW_ <= 0) return;
        zoom_ = float(v[3]);
        fitPage_ = false;
        Relayout(false);
        const int p = std::clamp(int(v[0]), 0, int(pages_.size()) - 1);
        scrollY_ = tops_[p] + float(v[1]) * (rowH_[p] + kGap);
        scrollX_ = float(v[2]);
        Clamp();
        if (v[4] != 0) ApplyFitPage(true);
        settleAt_ = NowMs() + 60;
        EnsureTimer();
        UpdateStatus();
        host.Invalidate();
    }

private:
    void Relayout(bool keepAnchor) {
        if (pages_.empty() || viewW_ <= 0) return;
        int anchor = 0;
        float frac = 0;
        if (keepAnchor && tops_.size() == pages_.size()) {
            anchor = PageAt(scrollY_);
            float h = rowH_[anchor] + kGap;
            frac = h > 0 ? (scrollY_ - tops_[anchor]) / h : 0;
        }
        size_t n = pages_.size();
        fit_ = FitBase();
        s_ = fit_ * zoom_;
        tops_.assign(n, 0.f);
        lefts_.assign(n, 0.f);
        rowH_.assign(n, 0.f);
        rowFirst_.assign(n, 0);
        rowLast_.assign(n, 0);
        // Rows: one page each, or a spread of two (the cover alone on the right when "Cover page separately" is on).
        float maxW = 0, maxL = 0, maxR = 0;
        for (size_t i = 0; i < n; ++i) {
            maxW = std::max(maxW, pages_[i].wPt);
            float& m = ColOf((int)i) == 0 ? maxL : maxR;
            m = std::max(m, pages_[i].wPt);
        }
        float gap = Spread() && maxL > 0 && maxR > 0 ? kSpine : 0.f;
        float y = kMargin;
        for (size_t i = 0; i < n;) {
            size_t last = Spread() && !(cover_ && i == 0) ? std::min(i + 1, n - 1) : i;
            float h = 0;
            for (size_t k = i; k <= last; ++k) h = std::max(h, pages_[k].hPt * s_);
            for (size_t k = i; k <= last; ++k) {
                tops_[k] = y; rowH_[k] = h; rowFirst_[k] = (int)i; rowLast_[k] = (int)last;
                if (!Spread()) lefts_[k] = kMargin + (maxW - pages_[k].wPt) * s_ / 2;
                else if (ColOf((int)k) == 0) lefts_[k] = kMargin + (maxL - pages_[k].wPt) * s_;   // right-aligned to the spine
                else lefts_[k] = kMargin + maxL * s_ + gap;
            }
            y += h + kGap;
            i = last + 1;
        }
        docH_ = y - kGap + kMargin;
        docW_ = (Spread() ? maxL + maxR : maxW) * s_ + gap + 2 * kMargin;
        if (keepAnchor && tops_.size() == n) scrollY_ = tops_[anchor] + frac * (rowH_[anchor] + kGap);
        Clamp();
    }

    bool Spread() const { return twoPages_ && pages_.size() > 1; }
    // Column of a page in a spread: 0 left, 1 right.
    int ColOf(int p) const { return !Spread() ? 0 : cover_ ? (p == 0 ? 1 : (p - 1) % 2) : p % 2; }
    // Width in pt of the content the zoom is relative to (one page column, or both columns of a spread).
    float ContentWpt() const {
        float maxW = 1, l = 0, r = 0;
        for (size_t i = 0; i < pages_.size(); ++i) {
            maxW = std::max(maxW, pages_[i].wPt);
            float& m = ColOf((int)i) == 0 ? l : r;
            m = std::max(m, pages_[i].wPt);
        }
        return Spread() ? std::max(1.f, l + r) : maxW;
    }
    // pt -> DIP scale at zoom 100% of "fit width".
    float FitBase() const {
        bool gap = Spread() && pages_.size() > (cover_ ? 1u : 0u);
        return std::max(0.01f, (viewW_ - 2 * kMargin - (gap ? kSpine : 0.f)) / ContentWpt());
    }
    void SetTwoPages(bool on, bool cover) {
        if (pages_.empty()) { twoPages_ = on; cover_ = cover; return; }
        int cur = CurrentPage();
        twoPages_ = sTwoPages = on;
        cover_ = sCover = cover;
        scrollX_ = 0;
        Relayout(false);
        if (fitPage_) ApplyFitPage(true); else GoToPage(cur);
        Log(L"pdf: %s%s, %zu pages, docW %.0f docH %.0f, zoom %d%%, page %d", on ? L"two pages" : L"single pages", on && cover ? L" (cover alone)" : L"",
            pages_.size(), docW_, docH_, ActualPercent(), CurrentPage() + 1);
        settleAt_ = NowMs() + 120;   // renders follow once the layout settled
        EnsureTimer();
        if (pill_) pill_->Invalidate();
        host.Invalidate();
    }
    // Previous / next page button and menu: a row (spread) at a time.
    void StepPage(int dir) {
        if (pages_.empty() || tops_.size() != pages_.size()) return;
        int cur = CurrentPage();
        int target = dir > 0 ? rowLast_[cur] + 1 : rowFirst_[cur] - 1;
        if (dir < 0 && target >= 0) target = rowFirst_[target];
        GoToPage(target);
        Log(L"pdf: step %d from page %d -> page %d (rows of %d)", dir, cur + 1, CurrentPage() + 1, rowLast_[cur] - rowFirst_[cur] + 1);
    }

    void Clamp() {
        scrollY_ = std::clamp(scrollY_, 0.f, std::max(0.f, docH_ - viewH_));
        scrollX_ = std::clamp(scrollX_, 0.f, std::max(0.f, docW_ - viewW_));
    }

    int PageAt(float y) const {
        auto it = std::upper_bound(tops_.begin(), tops_.end(), y);
        int i = int(it - tops_.begin()) - 1;
        return rowFirst_[std::clamp(i, 0, (int)tops_.size() - 1)];   // first page of the row
    }

    void VisibleRange(int* a, int* b) const {
        if (tops_.empty() || tops_.size() != pages_.size()) { *a = 0; *b = -1; return; }
        *a = PageAt(scrollY_);
        *b = rowLast_[PageAt(scrollY_ + viewH_)];
    }

    // The page taking most of the view (ties: the upper one) - what "Page x of y" shows.
    int CurrentPage() const {
        // right after a jump (page pill, go to page, link) the target is current even if it is a short
        // landscape page and its neighbour fills more of the view
        if (navPage_ >= 0 && navPage_ < (int)pages_.size() && scrollY_ == navY_) return navPage_;
        int a, b;
        VisibleRange(&a, &b);
        int best = std::max(a, 0);
        float bestH = -1;
        for (int p = a; p <= b; ++p) {
            float top = tops_[p] - scrollY_, bot = top + pages_[p].hPt * s_;
            float vis = std::min(bot, viewH_) - std::max(top, 0.f);
            if (vis > bestH + 0.5f) { bestH = vis; best = p; }
        }
        return best;
    }

    D2D1_POINT_2F PageOrigin(int p) const {
        float contentW = std::max(viewW_, docW_);
        return D2D1::Point2F((contentW - docW_) / 2 + lefts_[p] - scrollX_, tops_[p] - scrollY_);
    }

    // Page whose rectangle contains pt (-1 = between pages / margins).
    int PageAtPoint(D2D1_POINT_2F pt) const {
        if (pages_.empty()) return -1;
        int r0 = PageAt(pt.y + scrollY_);
        for (int p = r0; p <= rowLast_[r0]; ++p) {
            D2D1_POINT_2F o = PageOrigin(p);
            if (pt.x >= o.x && pt.y >= o.y && pt.x <= o.x + pages_[p].wPt * s_ && pt.y <= o.y + pages_[p].hPt * s_) return p;
        }
        return -1;
    }
    // The page of the row under pt.y that is horizontally nearest to pt.x (selection dragged past a page edge).
    int PageNear(D2D1_POINT_2F pt) const {
        int r0 = PageAt(std::clamp(pt.y, 0.f, viewH_) + scrollY_), best = r0;
        float bd = 1e30f;
        for (int p = r0; p <= rowLast_[r0]; ++p) {
            D2D1_POINT_2F o = PageOrigin(p);
            float w = pages_[p].wPt * s_, d = pt.x < o.x ? o.x - pt.x : pt.x > o.x + w ? pt.x - o.x - w : 0.f;
            if (d < bd) { bd = d; best = p; }
        }
        return best;
    }

    D2D1_POINT_2F ToPage(int p, D2D1_POINT_2F pt) const {
        D2D1_POINT_2F o = PageOrigin(p);
        return D2D1::Point2F((pt.x - o.x) / s_, (pt.y - o.y) / s_);
    }

    const PdfLink* LinkAt(D2D1_POINT_2F pt) const {
        int p = PageAtPoint(pt);
        if (p < 0 || !pages_[p].text) return nullptr;
        D2D1_POINT_2F q = ToPage(p, pt);
        for (auto& l : pages_[p].text->links)
            if (q.x >= l.r.left && q.x <= l.r.right && q.y >= l.r.top && q.y <= l.r.bottom) return &l;
        return nullptr;
    }

    bool OverText(D2D1_POINT_2F pt) const {
        int p = PageAtPoint(pt);
        if (p < 0 || !pages_[p].text) return false;
        D2D1_POINT_2F q = ToPage(p, pt);
        float slack = 1.5f;
        for (auto& b : pages_[p].text->boxes)
            if (b.right > b.left && q.x >= b.left - slack && q.x <= b.right + slack && q.y >= b.top - slack && q.y <= b.bottom + slack)
                return true;
        return false;
    }

    // Caret position nearest to pt (prefers characters on the same line). exact: pt must be on a page.
    bool PosAt(D2D1_POINT_2F pt, SelPos* out, bool exact = false) const {
        if (pages_.empty()) return false;
        int p = PageAtPoint(pt);
        if (p < 0) {
            if (exact) return false;
            p = PageNear(pt);
        }
        const PageText* t = pages_[p].text.get();
        if (!t || t->boxes.empty()) return false;
        D2D1_POINT_2F q = ToPage(p, pt);
        int best = -1;
        float bestD = 1e30f;
        for (int i = 0; i < (int)t->boxes.size(); ++i) {
            const auto& b = t->boxes[i];
            if (b.right <= b.left) continue;
            float dy = q.y < b.top ? b.top - q.y : q.y > b.bottom ? q.y - b.bottom : 0.f;
            float dx = q.x < b.left ? b.left - q.x : q.x > b.right ? q.x - b.right : 0.f;
            float d = dy * 6.f + dx;
            if (d < bestD) { bestD = d; best = i; }
        }
        if (best < 0) return false;
        const auto& b = t->boxes[best];
        out->page = p;
        out->idx = best + (q.x > (b.left + b.right) / 2 ? 1 : 0);
        return true;
    }

    void SelectWord(SelPos p) {
        const PageText* t = pages_[p.page].text.get();
        if (!t || t->chars.empty()) return;
        int n = (int)t->chars.size(), i = std::clamp(p.idx, 0, n - 1);
        if (i > 0 && !IsWordChar(t->chars[i]) && IsWordChar(t->chars[i - 1])) --i;
        int a = i, b = i;
        if (i < n && IsWordChar(t->chars[i])) {
            while (a > 0 && IsWordChar(t->chars[a - 1])) --a;
            while (b < n && IsWordChar(t->chars[b])) ++b;
        } else {
            b = std::min(n, i + 1);
        }
        selA_ = {p.page, a};
        selB_ = {p.page, b};
        hasSel_ = true;
        host.Invalidate();
    }

    void SelectAllOnPage(int p) {
        if (p < 0 || p >= (int)pages_.size()) return;
        if (!pages_[p].text) RequestText(p);
        int n = pages_[p].text ? (int)pages_[p].text->chars.size() : 1 << 30;   // exact count once loaded
        selA_ = {p, 0};
        selB_ = {p, n};
        hasSel_ = true;
        host.Invalidate();
    }

    void CopySelection() {
        if (!hasSel_ || selA_ == selB_ || !session_ || !PdfEngine::Get().api.text) return;
        SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
        auto s = session_;
        HWND owner = host.Window();
        PdfEngine::Get().Push([s, a, b, owner] { CopyJob(s, a, b, owner); });
    }

    void DrawSelection(ID2D1DeviceContext* dc, int p, D2D1_POINT_2F o) {
        if (!hasSel_ || selA_ == selB_ || !pages_[p].text) return;
        SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
        if (p < a.page || p > b.page) return;
        int n = (int)pages_[p].text->boxes.size();
        int s0 = p == a.page ? std::clamp(a.idx, 0, n) : 0, s1 = p == b.page ? std::clamp(b.idx, 0, n) : n;
        DrawCharRange(dc, p, o, s0, s1, Hex(0x0A64D2, 0.32f));
    }

    void DrawMatches(ID2D1DeviceContext* dc, int p, D2D1_POINT_2F o) {
        if (matches_.empty() || !pages_[p].text) return;
        auto lo = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{p, 0, 0});
        int n = (int)pages_[p].text->boxes.size();
        for (auto it = lo; it != matches_.end() && it->item == p; ++it) {
            bool cur = curMatch_ >= 0 && &*it == &matches_[curMatch_];
            int s0 = std::min<int>(it->pos, n), s1 = std::min<int>(it->pos + it->len, n);
            DrawCharRange(dc, p, o, s0, s1, cur ? Hex(0xFF8C1A, 0.55f) : Hex(0xFFD000, 0.45f));
        }
    }

    // Fill the boxes of chars [s0, s1) of page p, merged into one rectangle per line.
    void DrawCharRange(ID2D1DeviceContext* dc, int p, D2D1_POINT_2F o, int s0, int s1, D2D1_COLOR_F color) {
        const PageText& t = *pages_[p].text;
        brush_->SetColor(color);
        // merge consecutive boxes on the same line into one rectangle
        D2D1_RECT_F run{};
        bool have = false;
        auto flush = [&] {
            if (have) dc->FillRectangle(D2D1::RectF(o.x + run.left * s_, o.y + run.top * s_, o.x + run.right * s_, o.y + run.bottom * s_), brush_.Get());
            have = false;
        };
        for (int i = s0; i < s1; ++i) {
            const auto& r = t.boxes[i];
            if (r.right <= r.left) continue;
            if (have) {
                float ov = std::min(run.bottom, r.bottom) - std::max(run.top, r.top);
                float hmin = std::min(run.bottom - run.top, r.bottom - r.top);
                if (ov > hmin * 0.5f && r.left >= run.left - 1 && r.left - run.right < (r.bottom - r.top) * 3) {
                    run.left = std::min(run.left, r.left); run.right = std::max(run.right, r.right);
                    run.top = std::min(run.top, r.top); run.bottom = std::max(run.bottom, r.bottom);
                    continue;
                }
                flush();
            }
            run = r;
            have = true;
        }
        flush();
    }

    void FollowLink(const PdfLink& l) {
        if (l.page >= 0) {
            if (l.spot && session_) PdfEngine::Get().Push([s = session_, p = l.page, x = l.x, y = l.y] { LinkJob(s, p, x, y); });
            else GoToPage(l.page);
            return;
        }
        std::wstring low = ToLower(l.uri);
        for (const wchar_t* scheme : {L"http://", L"https://", L"mailto:", L"ftp://"})
            if (low.rfind(scheme, 0) == 0) { LaunchUrl(host, l.uri); return; }
        if (low.rfind(L"www.", 0) == 0) { LaunchUrl(host, L"https://" + l.uri); return; }
        Log(L"pdf: link not opened (scheme): %s", l.uri.c_str());
    }

    void GoToPage(int p, float yPt = -1) {
        if (pages_.empty()) return;
        p = std::clamp(p, 0, (int)pages_.size() - 1);
        pendingY_ = 0;
        scrollY_ = tops_[p] - kGap / 2 + (yPt > 0 ? yPt * s_ - kGap : 0);
        Clamp();
        navPage_ = p;
        navY_ = scrollY_;
        UpdateStatus();
        if (pill_) { pill_->Poke(); pill_->Invalidate(); }
        host.Invalidate();
    }

    void ZoomAt(float z, float cx, float cy) {
        z = std::clamp(z, 0.1f, 10.f);
        fitPage_ = false;
        if (std::fabs(z - zoom_) < 1e-4f || pages_.empty()) return;
        float docX = (scrollX_ + cx), docY = (scrollY_ + cy);
        float contentW = std::max(viewW_, docW_);
        float relX = (docX - contentW / 2) / s_;    // pt from the page column center
        float oldS = s_;
        int anchor = PageAt(docY);
        float inPage = (docY - tops_[anchor]) / oldS;   // pt from the page top
        zoom_ = z;
        Relayout(false);
        float newContentW = std::max(viewW_, docW_);
        scrollY_ = tops_[anchor] + inPage * s_ - cy;
        scrollX_ = newContentW / 2 + relX * s_ - cx;
        Clamp();
        settleAt_ = NowMs() + 180;   // re-render at the new resolution once zooming stops
        EnsureTimer();
        if (pill_) pill_->Invalidate();
        host.Invalidate();
    }

    // Zoom as people know it: 100% = real size (72 pt = 96 DIP).
    int ActualPercent() const { return int(std::lround(s_ * 72.f / 96.f * 100.f)); }
    void SetActualPercent(int pct) {
        if (fit_ <= 0) return;
        ZoomAt(pct / 100.f * 96.f / 72.f / fit_, viewW_ / 2, viewH_ / 2);
    }
    void FitWidth() {
        fitPage_ = false;
        ZoomAt(1.f, viewW_ / 2, 0);
        if (pill_) pill_->Invalidate();
    }
    void ApplyFitPage(bool scrollToPage) {
        if (pages_.empty() || fit_ <= 0) return;
        int cur = CurrentPage();
        float wPt = 0, hPt = 0;   // the page, or the spread, that gets fitted
        for (int k = rowFirst_[cur]; k <= rowLast_[cur]; ++k) { wPt += pages_[k].wPt; hPt = std::max(hPt, pages_[k].hPt); }
        float avail = viewW_ - 2 * kMargin - (rowLast_[cur] > rowFirst_[cur] ? kSpine : 0.f);
        float sPage = std::min(avail / std::max(1.f, wPt), (viewH_ - 2 * kMargin) / std::max(1.f, hPt));
        zoom_ = std::max(0.05f, sPage / FitBase());
        Relayout(false);
        if (scrollToPage) { scrollY_ = tops_[cur] - kMargin; Clamp(); }
        fitPage_ = true;
        settleAt_ = NowMs() + 120;
        EnsureTimer();
        if (pill_) pill_->Invalidate();
        host.Invalidate();
    }

    void RequestText(int p) {
        if (!session_ || !PdfEngine::Get().api.text || pages_[p].textReq) return;
        pages_[p].textReq = true;
        auto s = session_;
        float w = pages_[p].wPt, h = pages_[p].hPt;
        PdfEngine::Get().Push([s, p, w, h] { TextJob(s, p, w, h); }, true);
    }

    // Whole-page renders are cheaper at reading scale. At high zoom use the
    // embedded page rotation and the same rounded physical dimensions as Render.
    // Document identity belongs to this session. Zoom and DPI are in fullW/H.
    bool Tiled(int page) const {
        if (!IsReady() || wholePages_ || viewW_ <= 0 || viewH_ <= 0 || maxBmp_ < kTile + 2 * kBleed) return false;
        const double scale = host.Scale();
        const double w = pages_[page].wPt * s_ * scale, h = pages_[page].hPt * s_ * scale;
        return w > 0 && h > 0 && w <= 131072 && h <= 131072 &&
               w * h > std::max(5e6, 2.5 * viewW_ * viewH_ * scale * scale) &&
               (std::ceil(viewW_ * scale / kTile) + 1) * (std::ceil(viewH_ * scale / kTile) + 1) <= 36;
    }

    void ClearTiles() {
        for (auto& t : tiles_) *t.clip.stop = true;
        tiles_.clear();
    }

    void OnTile(const Clip& clip, std::shared_ptr<std::vector<uint8_t>> px, bool failed) {
        --inFlight_;
        if (!*clip.stop) {
            if (failed) wholePages_ = true;
            for (auto& t : tiles_) if (t.clip.stop == clip.stop) t.pixels = std::move(px);
        }
        host.Invalidate();
    }

    void DrawTiles(ID2D1DeviceContext* dc, int page, float x0, float y0, float scale) {
        const int w = int(std::lround(pages_[page].wPt * s_ * scale)), h = int(std::lround(pages_[page].hPt * s_ * scale));
        const int x1 = std::min(w, int(std::ceil((viewW_ - x0) * scale)));
        const int y1 = std::min(h, int(std::ceil((viewH_ - y0) * scale)));
        const int left = std::max(0, int(std::lround(-x0 * scale))), top = std::max(0, int(std::lround(-y0 * scale)));
        for (int y = top / kTile * kTile; y < y1; y += kTile) for (int x = left / kTile * kTile; x < x1; x += kTile) {
            auto at = std::find_if(tiles_.begin(), tiles_.end(), [&](const Tile& t) {
                const Clip& c = t.clip;
                return c.page == page && c.fullW == w && c.fullH == h && c.x == x && c.y == y;
            });
            if (at == tiles_.end()) {
                if (tiles_.size() >= 80) { wholePages_ = true; return; }
                auto& t = tiles_.emplace_back();
                t.clip = {page, w, h, x, y, std::min(w - x, kTile), std::min(h - y, kTile), std::make_shared<std::atomic<bool>>(false)};
                at = tiles_.end() - 1;
            }
            auto& t = *at;
            const Clip& c = t.clip;
            t.seen = frame_;
            t.distance = std::abs(x0 + (x + c.w * .5f) / scale - viewW_ / 2) + std::abs(y0 + (y + c.h * .5f) / scale - viewH_ / 2);
            if (t.pixels) {
                auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                const int stride = c.w + 2 * kBleed;
                if (FAILED(dc->CreateBitmap(D2D1::SizeU(stride, c.h + 2 * kBleed), t.pixels->data(), stride * 4, bp, &t.bmp))) wholePages_ = true;
                t.pixels.reset();
            }
            if (t.bmp) {
                const auto dst = D2D1::RectF(x0 + x / scale, y0 + y / scale, x0 + (x + c.w) / scale, y0 + (y + c.h) / scale);
                const auto src = D2D1::RectF(kBleed, kBleed, float(c.w + kBleed), float(c.h + kBleed));
                dc->DrawBitmap(t.bmp.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, src);
            }
        }
    }

    void FinishTiles() {
        if (tiles_.empty()) return;
        // Drop offscreen buffers immediately. Token identity fences late
        // replies even after returning to the same area or losing the device.
        std::erase_if(tiles_, [&](Tile& t) {
            if (!wholePages_ && t.seen == frame_) return false;
            *t.clip.stop = true;
            return true;
        });
        if (tiles_.size() > 40) { wholePages_ = true; ClearTiles(); }
        if (wholePages_) { host.Invalidate(); return; }
        if (!session_ || NowMs() < settleAt_) return;
        while (inFlight_ < 2) {
            Tile* best = nullptr;
            for (auto& t : tiles_) if (!t.queued && (!best || t.distance < best->distance)) best = &t;
            if (!best) break;
            // Account for the tile buffers before scheduling new work.
            if (!inFlight_) Evict();
            best->queued = true;
            ++inFlight_;
            PdfEngine::Get().Push([s = session_, c = best->clip] {
                RenderJob(s, c.page, c.w + 2 * kBleed, c.h + 2 * kBleed, {}, c);
            });
        }
    }

    void RequestRenders() {
        if (!session_ || pages_.empty()) return;
        int a, b;
        VisibleRange(&a, &b);
        if (b < a) return;
        float scale = host.Scale();
        int lo = std::max(0, a - 1), hi = std::min((int)pages_.size() - 1, b + 1);
        // order: visible pages from the viewport center outwards, then the neighbors
        std::vector<int> order;
        int mid = PageAt(scrollY_ + viewH_ / 2);
        order.push_back(mid);
        for (int d = 1; d <= hi - lo; ++d) {
            if (mid + d <= b) order.push_back(mid + d);
            if (mid - d >= a) order.push_back(mid - d);
        }
        if (tiles_.empty()) {
            if (b + 1 <= hi) order.push_back(b + 1);
            if (a - 1 >= lo) order.push_back(a - 1);
        }
        std::vector<std::pair<int, int>> wanted;
        std::vector<std::tuple<int, int, int>> jobs;
        for (int p : order) {
            Page& pg = pages_[p];
            if (Tiled(p)) continue;
            double w = pg.wPt * s_ * scale, h = pg.hPt * s_ * scale;
            double k = std::min({1.0, std::sqrt(kMaxPagePixels / std::max(1.0, w * h)), maxBmp_ / std::max(w, h)});
            int needW = std::max(1, int(std::lround(w * k))), needH = std::max(1, int(std::lround(h * k)));
            bool have = pg.bmpW == needW || (pg.px && pg.pxW == needW);
            if (have || pg.failW == needW) continue;
            wanted.push_back({p, needW});
            if (pg.reqW == needW) continue;   // already queued
            pg.reqW = needW;
            jobs.emplace_back(p, needW, needH);
        }
        {
            std::lock_guard<std::mutex> lk(session_->mx);
            session_->wanted = wanted;
        }
        auto s = session_;
        for (auto& [p, w, h] : jobs) PdfEngine::Get().Push([s, p = p, w = w, h = h] { RenderJob(s, p, w, h); });
        // text + links of the visible pages (after their renders: the low queue runs when idle)
        for (int p = a; p <= b; ++p) { RequestText(p); if (pages_[p].text) pages_[p].textUsed = ++textClock_; }
    }

    void Evict() {
        double total = double(tiles_.size()) * (kTile + 2 * kBleed) * (kTile + 2 * kBleed) * 4;
        for (auto& p : pages_) total += double(p.bmpW) * p.bmpH * 4 + (p.px ? double(p.pxW) * p.pxH * 4 : 0);
        if (total <= kCacheBytes) return;
        int a, b;
        VisibleRange(&a, &b);
        while (total > kCacheBytes) {
            int victim = -1;
            for (int i = 0; i < (int)pages_.size(); ++i) {
                const int margin = tiles_.empty() ? 1 : 0;
                if (i >= a - margin && i <= b + margin) continue;
                if (!pages_[i].bmp && !pages_[i].px) continue;
                if (victim < 0 || pages_[i].used < pages_[victim].used) victim = i;
            }
            if (victim < 0) break;
            Page& v = pages_[victim];
            total -= double(v.bmpW) * v.bmpH * 4 + (v.px ? double(v.pxW) * v.pxH * 4 : 0);
            v.bmp.Reset(); v.bmpW = v.bmpH = 0; v.px.reset();
        }
    }

    void UpdateStatus() {
        if (pages_.empty()) return;
        int cur = CurrentPage();
        int z = ActualPercent();
        if (ocrPage_ >= 0 && ocrPage_ != cur) { ClearOcr(); host.InfoChanged(); }
        if (cur == statusPage_ && z == statusZoom_) return;
        statusPage_ = cur;
        statusZoom_ = z;
        std::wstring st = Format(L"Page %d of %d", cur + 1, (int)pages_.size()) + L" · " +
                          PaperName(pages_[cur].wPt, pages_[cur].hPt) + L" · " + FormatSize(file_.size);
        if (std::fabs(zoom_ - 1.f) > 1e-3f) st += Format(L" · %d%%", z);
        host.SetStatus(st);
        if (pill_) pill_->Invalidate();
    }

    // ---- page pill (bottom centre overlay)
    void CreatePill() {
        if (pill_) return;
        pill_ = host.CreateOverlay();
        LayoutPill(0);
        pill_->Place(ui::Anchor::BottomCenter, kPillShL + pillW_ + 2 * ui::Tok::PillPad + kPillShR,
                     kPillShT + ui::Tok::PillH + kPillShB, ui::Tok::S2);
        pill_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderPill(rt, sz); };
        pill_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w) { return PillMouse(m, p, w); };
        pill_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            c = {{&prev_, L"Previous page"}, {&pageBtn_, Format(L"Page %d of %d, go to page", CurrentPage() + 1, (int)pages_.size()), false, true},
                 {&next_, L"Next page"}, {&zoomOut_, L"Zoom out"}, {&pctBtn_, Format(L"Zoom %d%%, actual size", (int)std::lround(zoom_ * 100))},
                 {&zoomIn_, L"Zoom in"}, {&fitBtn_, L"Fit to width"}, {&twoBtn_, L"Two pages", true}};
        };
        field_.digitsOnly = true;
        field_.maxLen = 6;
    }

    // [<] [Page 3 of 12] [>]  |  [-] [100%] [+] [fit width]   - ui::Row + Tok spacing
    void LayoutPill(float width) {
        namespace Tok = ui::Tok;
        // Page button wide enough for "Page 888 of 888" with this document's digit count.
        int digits = 1;
        for (size_t n = pages_.size(); n >= 10; n /= 10) ++digits;
        float w[8] = {Tok::Btn, std::max(108.f, 72.f + 2 * 8.f * digits), Tok::Btn, Tok::Btn, 56, Tok::Btn, Tok::Btn, Tok::Btn};
        int s[8];
        auto build = [&](ui::Row& r) {
            for (int k = 0; k < 8; ++k) {
                if (k == 3 && w[3] > 0) r.SepLeft();
                s[k] = w[k] > 0 ? r.Left(w[k]) : -1;
            }
        };
        if (width <= 0) {
            ui::Row probe(D2D1::RectF(0, 0, 0, Tok::Btn));
            build(probe);
            width = pillW_ = probe.MinWidth();
        }
        // In a narrow window: without two pages, fit, the percentage and in the end the zoom buttons.
        const ui::Row r = FitRow(D2D1::RectF(kPillShL + Tok::PillPad, kPillShT + Tok::PillPad, kPillShL + Tok::PillPad + width,
                                             kPillShT + Tok::PillPad + Tok::Btn), w, {7, 6, 4, 3, 5}, build);
        ui::Button* b[8] = {&prev_, &pageBtn_, &next_, &zoomOut_, &pctBtn_, &zoomIn_, &fitBtn_, &twoBtn_};
        for (int k = 0; k < 8; ++k) b[k]->rect = r.Rect(s[k]);
        pillSeps_ = r.Separators();
    }

    bool RenderPill(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
        namespace Tok = ui::Tok;
        const Theme& th = host.GetTheme();
        ui::Painter p(rt, th, host.DWrite());
        D2D1_RECT_F panel{kPillShL, kPillShT, sz.width - kPillShR, kPillShT + Tok::PillH};
        p.Panel(panel, Tok::Radius);
        LayoutPill(panel.right - panel.left - 2 * Tok::PillPad);
        float cy = (panel.top + panel.bottom) / 2;
        int n = (int)pages_.size(), cur = CurrentPage();
        bool rows = tops_.size() == pages_.size();
        prev_.enabled = rows && rowFirst_[cur] > 0;
        next_.enabled = rows && rowLast_[cur] + 1 < n;
        for (auto& s : pillSeps_) p.FillRound(s, 0, th.border);
        p.IconButton(prev_, ui::Icon::Left, Tok::Icon);
        p.IconButton(next_, ui::Icon::Right, Tok::Icon);
        auto hoverFill = [&](ui::Button& b) {
            float h = std::max(b.hoverAnim.Value(), b.pressed ? 1.f : 0.f);
            if (h > 0.01f) p.FillRound(b.rect, Tok::RadiusSm, ui::WithAlpha(th.subtleHover, th.subtleHover.a * h));
        };
        if (editing_) {
            float fw = 16.f + 8.f * std::max<size_t>(2, std::to_wstring(n).size());
            D2D1_RECT_F fr = D2D1::RectF(pageBtn_.rect.left + Tok::S1, cy - 14, pageBtn_.rect.left + Tok::S1 + fw, cy + 14);
            field_.focused = true;
            field_.Draw(p, rt, host.DWrite(), fr, L"", Tok::Text, true, 1);
            p.Text(Format(L"of %d", n), D2D1::RectF(fr.right + Tok::S2, panel.top, pageBtn_.rect.right, panel.bottom), Tok::Text, th.textDim, 0);
        } else {
            hoverFill(pageBtn_);
            p.Text(Format(L"Page %d of %d", cur + 1, n), pageBtn_.rect, Tok::Text, th.text, 1);
        }
        if (Shown(zoomOut_)) p.IconButton(zoomOut_, ui::Icon::ZoomOut, Tok::Icon);
        if (Shown(pctBtn_)) {
            hoverFill(pctBtn_);
            p.Text(Format(L"%d%%", ActualPercent()), pctBtn_.rect, Tok::Text, th.text, 1);
        }
        if (Shown(zoomIn_)) p.IconButton(zoomIn_, ui::Icon::ZoomIn, Tok::Icon);
        fitBtn_.toggled = !fitPage_ && std::fabs(zoom_ - 1.f) < 1e-3f;
        if (Shown(fitBtn_)) p.IconButton(fitBtn_, ui::Icon::FitPage, Tok::Icon);
        // "Two pages": two page outlines side by side (Segoe Fluent Icons has no glyph for it)
        twoBtn_.enabled = n > 1;
        twoBtn_.toggled = twoPages_;
        if (Shown(twoBtn_)) {
            p.IconButton(twoBtn_, L' ', Tok::Icon);
            D2D1_COLOR_F c = !twoBtn_.enabled ? th.textDisabled : twoPages_ ? th.accent : th.text;
            float cx = (twoBtn_.rect.left + twoBtn_.rect.right) / 2, cy2 = (twoBtn_.rect.top + twoBtn_.rect.bottom) / 2;
            p.StrokeRound(D2D1::RectF(cx - 7.5f, cy2 - 5.5f, cx - 0.75f, cy2 + 5.5f), 1.5f, c, 1.5f);
            p.StrokeRound(D2D1::RectF(cx + 0.75f, cy2 - 5.5f, cx + 7.5f, cy2 + 5.5f), 1.5f, c, 1.5f);
        }
        for (auto* b : {&prev_, &next_, &pageBtn_, &zoomOut_, &pctBtn_, &zoomIn_, &fitBtn_, &twoBtn_})
            if (b->hoverAnim.Running()) return true;
        return false;
    }

    bool PillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_MOUSEWHEEL) { OnMouse(msg, D2D1::Point2F(viewW_ / 2, viewH_ / 2), wp); return true; }
        if (prev_.Track(msg, pt)) { StepPage(-1); return true; }
        if (next_.Track(msg, pt)) { StepPage(1); return true; }
        if (twoBtn_.Track(msg, pt) && twoBtn_.enabled) { SetTwoPages(!twoPages_, cover_); return true; }
        if (zoomOut_.Track(msg, pt)) { ZoomAt(zoom_ / 1.25f, viewW_ / 2, viewH_ / 2); return true; }
        if (zoomIn_.Track(msg, pt)) { ZoomAt(zoom_ * 1.25f, viewW_ / 2, viewH_ / 2); return true; }
        if (fitBtn_.Track(msg, pt)) { FitWidth(); return true; }
        if (pctBtn_.Track(msg, pt)) { SetActualPercent(100); return true; }   // click the % = actual size
        bool onPage = pageBtn_.Track(msg, pt);
        if (editing_) {
            if (msg == WM_LBUTTONDOWN && field_.Hit(pt)) { field_.MouseAt(pt, true, GetKeyState(VK_SHIFT) < 0); pill_->Invalidate(); return true; }
            if (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON) && field_.Hit(pt)) { field_.MouseAt(pt, false, false); pill_->Invalidate(); return true; }
            if (msg == WM_LBUTTONDOWN && !ui::InRect(pageBtn_.rect, pt)) { EndPageEdit(false); return true; }
            return msg != WM_MOUSELEAVE;
        }
        if (onPage && pages_.size() > 1) { BeginPageEdit(); return true; }
        return msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK;
    }

    void BeginPageEdit() {
        if (pages_.size() < 2) return;
        CreatePill();
        editing_ = true;
        field_.Set(std::to_wstring(CurrentPage() + 1));
        field_.SelectAll();
        field_.focused = true;
        pill_->Keep(true);
        pill_->Poke();
        pill_->Invalidate();
    }

    void EndPageEdit(bool commit) {
        if (!editing_) return;
        editing_ = false;
        field_.focused = false;
        if (commit && !field_.text.empty()) GoToPage(_wtoi(field_.text.c_str()) - 1);
        if (pill_) { pill_->Keep(false); pill_->Poke(); pill_->Invalidate(); }
    }

    FileInfo file_;
    std::shared_ptr<PdfSession> session_;
    std::vector<InfoRow> docInfo_;   // Info dictionary etc. (InfoJob)
public:
    std::vector<InfoRow> docAdv_;    // 2.2 advanced document facts (InfoJob)
private:
    InfoSection fonts_;              // 2.2 advanced fonts / form fields (FontsJob, lazy)
    bool fontsReq_ = false;
    std::vector<Page> pages_;
    std::vector<float> tops_;        // top of the page's row
    std::vector<float> lefts_, rowH_;   // left edge in the document (DIP), height of the row
    std::vector<int> rowFirst_, rowLast_;   // first / last page of the page's row
    static inline bool sTwoPages = false, sCover = false;   // remembered for the next PDF of this session
    bool twoPages_ = sTwoPages, cover_ = sCover;
    float viewW_ = 0, viewH_ = 0, s_ = 1, zoom_ = 1, fit_ = 1, docW_ = 0, docH_ = 0;
    float scrollX_ = 0, scrollY_ = 0, pendingY_ = 0;
    bool fitPage_ = false;
    int navPage_ = -1;       // page of the last jump, while the view hasn't moved since
    float navY_ = -1;
    double settleAt_ = 0, openT0_ = 0;
    bool timerOn_ = false;
    int maxBmp_ = 16384;
    uint64_t frame_ = 0, textClock_ = 0;
    int statusPage_ = -1, statusZoom_ = -1;
    Drag drag_ = Drag::None;
    D2D1_POINT_2F dragPt_{}, lastPt_{};
    float dragY0_ = 0, dragX0_ = 0;
    D2D1_RECT_F vthumb_{};
    bool barHot_ = false;
    ComPtr<ID2D1SolidColorBrush> brush_;
    // selection / links
    bool hasSel_ = false;
    SelPos selA_, selB_;
    PdfLink downLink_{};
    bool hasDownLink_ = false;

    PdfLink ctxLink_{};
    bool ctxHasLink_ = false;
    int ctxPage_ = -1;
    // page pill
    std::shared_ptr<ui::Overlay> pill_;
    ui::Button prev_, next_, pageBtn_, zoomOut_, pctBtn_, zoomIn_, fitBtn_, twoBtn_;
    std::vector<D2D1_RECT_F> pillSeps_;
    float pillW_ = 0;
    // the overlay is larger than the pill by the shadow Painter::Panel draws
    static constexpr float kPillShL = 5, kPillShT = 2, kPillShR = 5, kPillShB = 9;
    TextField field_;
    bool editing_ = false;
    // find
    std::unique_ptr<FindBar> find_;
    std::vector<FindMatch> matches_;   // item = page, pos = char index, len = char count
    int curMatch_ = -1, findFromPage_ = 0;
    std::shared_ptr<std::atomic<uint64_t>> findGen_ = std::make_shared<std::atomic<uint64_t>>(0);

public:
    void OnFindBatch(uint64_t gen, const std::vector<FindMatch>& batch, bool done) {
        if (gen != findGen_->load() || !find_ || !find_->IsOpen()) return;
        bool capped = false;
        for (auto& m : batch) {
            if (matches_.size() >= kMaxMatches) { capped = true; break; }
            matches_.push_back(m);
            // first match at or after the page that was current when the search started
            if (curMatch_ < 0 && m.item >= findFromPage_) { curMatch_ = (int)matches_.size() - 1; RevealMatch(); }
        }
        if (capped) { findGen_->fetch_add(1); done = true; }
        if (done && curMatch_ < 0 && !matches_.empty()) { curMatch_ = 0; RevealMatch(); }
        find_->SetResult(curMatch_, (int)matches_.size(), !done, capped);
        host.Invalidate();
    }

private:
    void OpenFind() {
        if (!PdfEngine::Get().api.text || pages_.empty()) return;
        if (!find_) {
            find_ = std::make_unique<FindBar>(host);
            find_->onChange = [this] { StartFind(); };
            find_->onStep = [this](int d) { FindStep(d); };
            find_->onClosed = [this] {
                findGen_->fetch_add(1);
                matches_.clear();
                curMatch_ = -1;
                host.Invalidate();
            };
        }
        std::wstring seed;
        if (hasSel_ && selA_.page == selB_.page && pages_[selA_.page].text) {
            SelPos a = std::min(selA_, selB_), b = std::max(selA_, selB_);
            const auto& ch = pages_[a.page].text->chars;
            if (b.idx > a.idx && b.idx - a.idx <= 100 && b.idx <= (int)ch.size()) seed = ch.substr(a.idx, b.idx - a.idx);
            if (seed.find_first_of(L"\r\n") != std::wstring::npos) seed.clear();
        }
        find_->Open(seed);
        host.Invalidate();
    }

    void StartFind() {
        uint64_t gen = findGen_->fetch_add(1) + 1;
        matches_.clear();
        curMatch_ = -1;
        std::wstring q = find_->Query();
        if (q.empty() || !session_) { find_->SetResult(-1, 0, false, false); host.Invalidate(); return; }
        find_->SetResult(-1, 0, true, false);
        findFromPage_ = CurrentPage();
        auto s = session_;
        auto live = findGen_;
        bool mc = find_->MatchCase();
        PdfEngine::Get().Push([s, live, gen, q, mc] { FindJob(s, live, gen, q, mc, 0); }, true);
        host.Invalidate();
    }

    void FindStep(int dir) {
        if (!find_ || matches_.empty()) return;
        int n = (int)matches_.size();
        curMatch_ = curMatch_ < 0 ? (dir > 0 ? 0 : n - 1) : (curMatch_ + dir + n) % n;
        RevealMatch();
        find_->SetResult(curMatch_, n, false, matches_.size() >= kMaxMatches);
        host.Invalidate();
    }

    // Scroll the current match into view (below the find bar), using its char box once known.
    void RevealMatch() {
        if (curMatch_ < 0) return;
        const FindMatch& m = matches_[curMatch_];
        int p = m.item;
        if (p < 0 || p >= (int)pages_.size()) return;
        const PageText* t = pages_[p].text.get();
        if (!t || m.pos >= t->boxes.size()) {
            RequestText(p);
            if (p != CurrentPage()) GoToPage(p);
            return;
        }
        const auto& b = t->boxes[m.pos];
        float y = tops_[p] + b.top * s_, y1 = tops_[p] + b.bottom * s_;
        if (y < scrollY_ + 64 || y1 > scrollY_ + viewH_ - 70) {
            pendingY_ = 0;
            scrollY_ = y - viewH_ / 3;
            Clamp();
        }
        float x = (std::max(viewW_, docW_) - docW_) / 2 + lefts_[p] + b.left * s_;
        if (x < scrollX_ || x > scrollX_ + viewW_ - 40) { scrollX_ = x - viewW_ / 3; Clamp(); }
        UpdateStatus();
        host.Invalidate();
    }

};

} // namespace

std::shared_ptr<Previewer> CreatePdfPreviewer(IHost& h) { return std::make_shared<PdfPreviewer>(h); }

// Shared with the Quick Edit PDF editor (src/edit/edit_pdf.cpp): PDFium is not thread-safe, not even across
// documents, so every PDFium call in the process runs on this one engine thread.
void PdfEngineRun(std::function<void()> fn, bool low) { PdfEngine::Get().Push(std::move(fn), low); }
bool PdfEngineEnsure(std::wstring& err) { return PdfEngine::Get().Ensure(err); }   // engine thread only

// First page as a picture (core/thumbs.h). Any thread but the engine's own.
static bool PageRaster(const std::wstring& path, std::shared_ptr<const std::string> data, int page, int px,
                       const std::function<bool()>& cancelled, thumbs::Pixels& out, int* count) {
    struct Job { int pages = 0; thumbs::Pixels px; bool ok = false; std::atomic<bool> stop{false}; HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~Job() { CloseHandle(done); } };
    auto job = std::make_shared<Job>();   // outlives a timed out wait
    PdfEngine::Get().Push([job, path, data, page, px] {
        struct Done { HANDLE e; ~Done() { SetEvent(e); } } done{job->done};
        auto& eng = PdfEngine::Get();
        std::wstring err;
        if (!eng.Ensure(err)) return;
        auto& api = eng.api;
        PdfSession s;
        struct Close { PdfSession& s; PdfApi& a; ~Close() { if (s.doc) a.FPDF_CloseDocument(s.doc); if (s.file != INVALID_HANDLE_VALUE) CloseHandle(s.file); } } close{s, api};
        if (data) {
            s.access.m_FileLen = static_cast<unsigned long>(data->size());
            s.access.m_Param = const_cast<std::string*>(data.get());
            s.access.m_GetBlock = [](void* p, unsigned long pos, unsigned char* dst, unsigned long n) -> int {
                const auto& src = *static_cast<const std::string*>(p);
                if (pos > src.size() || n > src.size() - pos) return 0;
                memcpy(dst, src.data() + pos, n);
                return 1;
            };
        } else {
            s.file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_RANDOM_ACCESS, nullptr);
            if (s.file == INVALID_HANDLE_VALUE) return;
            LARGE_INTEGER sz{};
            if (!GetFileSizeEx(s.file, &sz) || sz.QuadPart <= 0 || sz.QuadPart >= 0xFFFFFFFFll) return;
            s.access.m_FileLen = (unsigned long)sz.QuadPart;
            s.access.m_GetBlock = GetBlock;
            s.access.m_Param = &s;
        }
        s.doc = api.FPDF_LoadCustomDocument(&s.access, nullptr);
        FS_SIZEF ps{};
        if (!s.doc || (job->pages = api.FPDF_GetPageCount(s.doc)) <= page || !api.FPDF_GetPageSizeByIndexF(s.doc, page, &ps) || !std::isfinite(ps.width) || !std::isfinite(ps.height) || ps.width <= 0 || ps.height <= 0) return;
        if (NoArtwork(api, s.doc, path)) return;
        double k = double(px) / std::max(ps.width, ps.height);
        int w = std::max(1, int(ps.width * k + .5)), h = std::max(1, int(ps.height * k + .5));
        FPDF_PAGE pg = api.FPDF_LoadPage(s.doc, page);
        if (!pg) return;
        job->px.bgra.resize(size_t(w) * h * 4);
        FPDF_BITMAP bmp = api.FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, job->px.bgra.data(), w * 4);
        if (bmp) {
            api.FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
            // A drawing with a hundred thousand lines: what is there after a second has to do, others are waiting.
            struct Pause { IFSDK_PAUSE pause; Job* job; ULONGLONG end; } p{{1, [](IFSDK_PAUSE* q) -> FPDF_BOOL {
                auto* s = reinterpret_cast<Pause*>(q);
                return s->job->stop || GetTickCount64() > s->end;
            }, nullptr}, job.get(), GetTickCount64() + 1000};
            const int r = api.FPDF_RenderPageBitmap_Start(bmp, pg, 0, 0, w, h, 0, FPDF_ANNOT, &p.pause);
            api.FPDF_RenderPage_Close(pg);
            api.FPDFBitmap_Destroy(bmp);
            for (size_t i = 3; i < job->px.bgra.size(); i += 4) job->px.bgra[i] = 255;
            job->px.w = w;
            job->px.h = h;
            job->ok = (data ? r == FPDF_RENDER_DONE : r != FPDF_RENDER_FAILED) && !job->stop;
        }
        api.FPDF_ClosePage(pg);
    }, true);
    for (const ULONGLONG end = GetTickCount64() + 10000; WaitForSingleObject(job->done, 50) != WAIT_OBJECT_0;)
        if ((cancelled && cancelled()) || GetTickCount64() > end) { job->stop = true; return false; }
    if (!job->ok) return false;
    if (count) *count = job->pages;
    out = std::move(job->px);
    return true;
}

bool PdfThumb(const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    return PageRaster(path, {}, 0, px, cancelled, out, nullptr);
}

bool PdfAttachment(std::shared_ptr<const std::string> data, int page, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out, int& count) {
    if (!data || data->empty() || data->size() > (12u << 20) || page < 0 || px < 1 || px > 2400) return false;
    return PageRaster({}, std::move(data), page, px, cancelled, out, &count);
}

} // namespace docs
} // namespace glimpse
