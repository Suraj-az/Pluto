// Build tool (build.ps1): the icons of PlutoMenu64.dll. One .ico per Segoe Fluent glyph of core/quick_actions.h and menu theme
// (dark ink for light menus, white ink for dark ones), sizes 16-48 as PNG entries, plus menu_icons.rc2 listing them with the ids
// qa::IconId gives. Same font as ui::Theme::iconFont (Segoe Fluent Icons, else Segoe MDL2 Assets).
//   menu_icons <out dir>                 icons + menu_icons.rc2
//   menu_icons --sheet <png> [hex ...]   contact sheet of glyphs (checking which code point is which picture)
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <string>
#include <vector>
#include "core/quick_actions.h"
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
using Microsoft::WRL::ComPtr;

static ComPtr<ID2D1Factory> g_d2d;
static ComPtr<IDWriteFactory> g_dw;
static ComPtr<IWICImagingFactory> g_wic;
static std::wstring g_font = L"Segoe Fluent Icons";

static bool FontExists(const wchar_t* name) {
    ComPtr<IDWriteFontCollection> c;
    UINT32 i = 0;
    BOOL ok = FALSE;
    return SUCCEEDED(g_dw->GetSystemFontCollection(&c)) && SUCCEEDED(c->FindFamilyName(name, &i, &ok)) && ok;
}

// px x px premultiplied BGRA of one glyph (or text, for the sheet labels) in `ink`.
static ComPtr<IWICBitmap> Render(const std::wstring& text, const wchar_t* font, float size, int w, int h, UINT32 ink, bool center = true) {
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<IDWriteTextFormat> tf;
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(g_wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return nullptr;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return nullptr;
    if (FAILED(g_dw->CreateTextFormat(font, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &tf))) return nullptr;
    tf->SetTextAlignment(center ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->CreateSolidColorBrush(D2D1::ColorF(ink), &br);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    rt->DrawText(text.c_str(), (UINT32)text.size(), tf.Get(), D2D1::RectF(0, 0, (float)w, (float)h), br.Get(),
                 D2D1_DRAW_TEXT_OPTIONS_NONE);
    if (FAILED(rt->EndDraw())) return nullptr;
    return bmp;
}

static bool EncodePng(IWICBitmap* b, std::vector<uint8_t>& out) {
    ComPtr<IStream> s;
    ComPtr<IWICBitmapEncoder> en;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &s)) || FAILED(g_wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) ||
        FAILED(en->Initialize(s.Get(), WICBitmapEncoderNoCache)) || FAILED(en->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)))
        return false;
    // Icons want straight alpha: convert from the premultiplied render.
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(g_wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(b, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    UINT w, h;
    b->GetSize(&w, &h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(fr->SetSize(w, h)) || FAILED(fr->SetPixelFormat(&pf)) || FAILED(fr->WriteSource(cv.Get(), nullptr)) || FAILED(fr->Commit()) || FAILED(en->Commit()))
        return false;
    HGLOBAL g = nullptr;
    GetHGlobalFromStream(s.Get(), &g);
    STATSTG st{};
    s->Stat(&st, STATFLAG_NONAME);
    void* p = GlobalLock(g);
    out.assign((uint8_t*)p, (uint8_t*)p + st.cbSize.QuadPart);
    GlobalUnlock(g);
    return true;
}

static bool WriteFileAll(const std::wstring& path, const void* data, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, data, (DWORD)n, &w, nullptr) && w == n;
    CloseHandle(h);
    return ok;
}

static bool WriteIco(const std::wstring& path, wchar_t glyph, UINT32 ink) {
    static const int sizes[] = {16, 20, 24, 32, 40, 48};
    std::vector<std::vector<uint8_t>> pngs;
    for (int px : sizes) {
        auto b = Render(std::wstring(1, glyph), g_font.c_str(), (float)px, px, px, ink);
        std::vector<uint8_t> png;
        if (!b || !EncodePng(b.Get(), png)) return false;
        pngs.push_back(std::move(png));
    }
    std::vector<uint8_t> f;
    auto put16 = [&](uint16_t v) { f.push_back(uint8_t(v)); f.push_back(uint8_t(v >> 8)); };
    auto put32 = [&](uint32_t v) { put16(uint16_t(v)); put16(uint16_t(v >> 16)); };
    put16(0); put16(1); put16((uint16_t)pngs.size());
    uint32_t off = 6 + 16 * (uint32_t)pngs.size();
    for (size_t i = 0; i < pngs.size(); ++i) {
        f.push_back(uint8_t(sizes[i])); f.push_back(uint8_t(sizes[i])); f.push_back(0); f.push_back(0);
        put16(1); put16(32); put32((uint32_t)pngs[i].size()); put32(off);
        off += (uint32_t)pngs[i].size();
    }
    for (auto& p : pngs) f.insert(f.end(), p.begin(), p.end());
    return WriteFileAll(path, f.data(), f.size());
}

static int Sheet(const std::wstring& png, std::vector<wchar_t> glyphs) {
    if (glyphs.empty()) glyphs = glimpse::qa::MenuGlyphs();
    const int cell = 72, cols = 8, rows = int((glyphs.size() + cols - 1) / cols);
    ComPtr<IWICBitmap> sheet;
    g_wic->CreateBitmap(cols * cell, rows * cell, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &sheet);
    ComPtr<ID2D1RenderTarget> rt;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    g_d2d->CreateWicBitmapRenderTarget(sheet.Get(), props, &rt);
    ComPtr<IDWriteTextFormat> gf, lf;
    g_dw->CreateTextFormat(g_font.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 32, L"en-us", &gf);
    g_dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11, L"en-us", &lf);
    gf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    lf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    ComPtr<ID2D1SolidColorBrush> br;
    rt->CreateSolidColorBrush(D2D1::ColorF(0x202020), &br);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(1, 1, 1, 1));
    for (size_t i = 0; i < glyphs.size(); ++i) {
        float x = float(i % cols * cell), y = float(i / cols * cell);
        wchar_t g = glyphs[i];
        rt->DrawText(&g, 1, gf.Get(), D2D1::RectF(x, y + 6, x + cell, y + 50), br.Get());
        wchar_t lab[8];
        swprintf_s(lab, L"%04X", (unsigned)g);
        rt->DrawText(lab, (UINT32)wcslen(lab), lf.Get(), D2D1::RectF(x, y + 52, x + cell, y + cell), br.Get());
    }
    rt->EndDraw();
    std::vector<uint8_t> out;
    return EncodePng(sheet.Get(), out) && WriteFileAll(png, out.data(), out.size()) ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fwprintf(stderr, L"usage: menu_icons <out dir> | --sheet <png> [hex ...]\n"); return 2; }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g_dw.GetAddressOf()))) ||
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic))))
        return 3;
    if (!FontExists(g_font.c_str())) g_font = L"Segoe MDL2 Assets";
    if (!wcscmp(argv[1], L"--sheet")) {
        if (argc < 3) return 2;
        std::vector<wchar_t> g;
        for (int i = 3; i < argc; ++i) g.push_back((wchar_t)wcstoul(argv[i], nullptr, 16));
        return Sheet(argv[2], g);
    }
    std::wstring dir = argv[1];
    CreateDirectoryW(dir.c_str(), nullptr);
    std::string rc = "// Generated by src\\menu\\tools\\menu_icons.cpp - do not edit.\r\n";
    auto glyphs = glimpse::qa::MenuGlyphs();
    for (auto g : glyphs) {
        for (int dark = 0; dark < 2; ++dark) {
            wchar_t name[64];
            swprintf_s(name, L"g_%04x_%s.ico", (unsigned)g, dark ? L"d" : L"l");
            std::wstring path = dir + L"\\" + name;
            if (!WriteIco(path, g, dark ? 0xFFFFFF : 0x1F1F1F)) { fwprintf(stderr, L"failed: %s\n", path.c_str()); return 1; }
            std::string p;
            for (wchar_t c : path) { if (c == L'\\') p += "\\\\"; else p += (char)c; }
            rc += std::to_string(glimpse::qa::IconId(g, dark != 0)) + " ICON \"" + p + "\"\r\n";
        }
    }
    if (!WriteFileAll(dir + L"\\menu_icons.rc2", rc.data(), rc.size())) return 1;
    wprintf(L"menu icons: %zu glyphs (%s)\n", glyphs.size(), g_font.c_str());
    return 0;
}
