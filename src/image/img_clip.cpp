// Pluto image module - putting images and text on the clipboard.
//
// Images go up as CF_DIBV5 (32 bpp, bottom-up, straight alpha - the layout Firefox/Chromium use;
// Windows synthesizes CF_DIB and CF_BITMAP from it for older apps) and, for images with
// transparency, also as the registered "PNG" format, which Office, browsers, Photoshop, Figma,
// GIMP and Paint.NET prefer because it keeps the alpha channel intact.
#include "image/img_common.h"
#include <algorithm>

namespace glimpse::img {

HRESULT BuildClipData(IWICImagingFactory* f, IWICBitmapSource* src0, int rot, bool alpha, ClipData& out) {
    ComPtr<IWICBitmapSource> src = src0;
    HRESULT hr;
    WICPixelFormatGUID pf{};
    src->GetPixelFormat(&pf);
    if (pf != GUID_WICPixelFormat32bppPBGRA) {
        ComPtr<IWICFormatConverter> c;
        if (FAILED(hr = f->CreateFormatConverter(&c))) return hr;
        if (FAILED(hr = c->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                      WICBitmapPaletteTypeCustom)))
            return hr;
        // The flip-rotator below reads per pixel: give it a cached bitmap, not a converter chain.
        ComPtr<IWICBitmap> b;
        if (FAILED(hr = f->CreateBitmapFromSource(c.Get(), WICBitmapCacheOnLoad, &b))) return hr;
        src = b;
    }
    rot &= 3;
    if (rot) {
        static const WICBitmapTransformOptions opt[] = {WICBitmapTransformRotate0, WICBitmapTransformRotate90,
                                                        WICBitmapTransformRotate180, WICBitmapTransformRotate270};
        ComPtr<IWICBitmapFlipRotator> fr;
        if (FAILED(hr = f->CreateBitmapFlipRotator(&fr)) || FAILED(hr = fr->Initialize(src.Get(), opt[rot]))) return hr;
        src = fr;
    }
    UINT w = 0, h = 0;
    if (FAILED(hr = src->GetSize(&w, &h))) return hr;
    if (!w || !h || (uint64_t)w * h * 4 > 0x7FFFFFFFull) return E_OUTOFMEMORY;

    // ---- CF_DIBV5
    size_t stride = (size_t)w * 4, bytes = sizeof(BITMAPV5HEADER) + stride * h;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return E_OUTOFMEMORY;
    auto* hd = (BITMAPV5HEADER*)GlobalLock(g);
    ZeroMemory(hd, sizeof *hd);
    hd->bV5Size = sizeof *hd;
    hd->bV5Width = (LONG)w;
    hd->bV5Height = (LONG)h;   // bottom-up: the layout every consumer handles
    hd->bV5Planes = 1;
    hd->bV5BitCount = 32;
    hd->bV5Compression = BI_BITFIELDS;
    hd->bV5SizeImage = (DWORD)(stride * h);
    hd->bV5RedMask = 0x00FF0000;
    hd->bV5GreenMask = 0x0000FF00;
    hd->bV5BlueMask = 0x000000FF;
    hd->bV5AlphaMask = 0xFF000000;
    hd->bV5CSType = LCS_sRGB;
    hd->bV5Intent = LCS_GM_IMAGES;
    BYTE* bits = (BYTE*)(hd + 1);
    for (UINT y = 0; y < h && SUCCEEDED(hr); ++y) {
        BYTE* row = bits + (size_t)(h - 1 - y) * stride;
        WICRect r{0, (INT)y, (INT)w, 1};
        hr = src->CopyPixels(&r, (UINT)stride, (UINT)stride, row);
        auto* px = (uint32_t*)row;
        for (UINT x = 0; x < w; ++x) {
            uint32_t p = px[x], a = p >> 24;
            if (!alpha) { px[x] = p | 0xFF000000u; continue; }
            if (a == 255 || a == 0) continue;
            // premultiplied -> straight
            uint32_t b = std::min(255u, ((p & 255) * 255 + a / 2) / a), gg = std::min(255u, (((p >> 8) & 255) * 255 + a / 2) / a),
                     rr = std::min(255u, (((p >> 16) & 255) * 255 + a / 2) / a);
            px[x] = (a << 24) | (rr << 16) | (gg << 8) | b;
        }
    }
    GlobalUnlock(g);
    if (FAILED(hr)) { GlobalFree(g); return hr; }
    out.dib = g;

    // ---- "PNG" (alpha only: for opaque images the DIB is lossless and enough)
    if (alpha) {
        ComPtr<IStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        ComPtr<IWICFormatConverter> conv;
        HRESULT h2 = CreateStreamOnHGlobal(nullptr, FALSE, &st);
        if (SUCCEEDED(h2)) h2 = f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
        if (SUCCEEDED(h2)) h2 = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(h2)) h2 = enc->CreateNewFrame(&fe, nullptr);
        if (SUCCEEDED(h2)) h2 = fe->Initialize(nullptr);
        if (SUCCEEDED(h2)) h2 = fe->SetSize(w, h);
        WICPixelFormatGUID want = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(h2)) h2 = fe->SetPixelFormat(&want);
        if (SUCCEEDED(h2)) h2 = f->CreateFormatConverter(&conv);
        if (SUCCEEDED(h2)) h2 = conv->Initialize(src.Get(), want, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(h2)) h2 = fe->WriteSource(conv.Get(), nullptr);
        if (SUCCEEDED(h2)) h2 = fe->Commit();
        if (SUCCEEDED(h2)) h2 = enc->Commit();
        HGLOBAL pg = nullptr;
        if (st && SUCCEEDED(GetHGlobalFromStream(st.Get(), &pg))) {
            if (SUCCEEDED(h2)) out.png = pg;
            else GlobalFree(pg);
        }
        if (FAILED(h2)) Log(L"clipboard PNG encode failed: 0x%08X", h2);
    }
    return S_OK;
}

bool AnyTransparent(const uint32_t* px, size_t n) {
    for (size_t i = 0; i < n; ++i) if (px[i] < 0xFA000000u) return true;
    return false;
}

bool AnyTransparent(IWICBitmap* b) {
    UINT w = 0, h = 0, stride = 0, size = 0;
    BYTE* px = nullptr;
    WICPixelFormatGUID pf{};
    ComPtr<IWICBitmapLock> lk;
    if (!b || FAILED(b->GetSize(&w, &h)) || FAILED(b->GetPixelFormat(&pf)) || (pf != GUID_WICPixelFormat32bppPBGRA && pf != GUID_WICPixelFormat32bppBGRA)) return false;
    WICRect r{0, 0, INT(w), INT(h)};
    if (FAILED(b->Lock(&r, WICBitmapLockRead, &lk)) || FAILED(lk->GetStride(&stride)) || FAILED(lk->GetDataPointer(&size, &px)) || !px) return false;
    for (UINT y = 0; y < h; ++y) if (AnyTransparent(reinterpret_cast<const uint32_t*>(px + size_t(y) * stride), w)) return true;
    return false;
}

namespace {
bool OpenClip(HWND owner) {
    // Another app (clipboard managers, RDP) may hold it for a moment.
    for (int i = 0; i < 8; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(15);
    }
    return false;
}
} // namespace

// Tests (PLUTO_TEST_CLIP_FILE): <path>.txt / .dib / .png instead of the user's clipboard.
static bool TestClip(const wchar_t* ext, const void* data, size_t n) {
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"PLUTO_TEST_CLIP_FILE", path, MAX_PATH);
    if (!len || len >= MAX_PATH) return false;
    if (n) {
        HANDLE f = CreateFileW((std::wstring(path) + ext).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD done = 0;
        if (f != INVALID_HANDLE_VALUE) { WriteFile(f, data, DWORD(n), &done, nullptr); CloseHandle(f); }
    }
    return true;
}

bool PutClipData(HWND owner, ClipData& d) {
    if (TestClip(L"", nullptr, 0)) {
        for (auto [h, ext] : {std::pair{d.dib, L".dib"}, {d.png, L".png"}})
            if (h) { TestClip(ext, GlobalLock(h), GlobalSize(h)); GlobalUnlock(h); }
        return d.dib != nullptr;
    }
    if (!d.dib || !OpenClip(owner)) return false;
    EmptyClipboard();
    bool ok = SetClipboardData(CF_DIBV5, d.dib) != nullptr;
    if (ok) d.dib = nullptr;   // owned by the system now
    if (ok && d.png) {
        static UINT cfPng = RegisterClipboardFormatW(L"PNG");
        if (cfPng && SetClipboardData(cfPng, d.png)) d.png = nullptr;
    }
    CloseClipboard();
    return ok;
}

bool PutClipText(HWND owner, const std::wstring& text) {
    if (TestClip(L"", nullptr, 0)) { const std::string u = WideToUtf8(text); return TestClip(L".txt", u.data(), u.size()); }
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return false;
    memcpy(GlobalLock(g), text.c_str(), bytes);
    GlobalUnlock(g);
    if (!OpenClip(owner)) { GlobalFree(g); return false; }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
    CloseClipboard();
    if (!ok) GlobalFree(g);
    return ok;
}

} // namespace glimpse::img
