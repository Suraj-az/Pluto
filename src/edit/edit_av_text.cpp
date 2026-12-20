// Pluto - Quick Edit video editor: text on the picture (titles, lower thirds, captions, subtitle lines) and .srt / .vtt.
//
// One drawing function (DrawTextItem) for both places: the canvas draws the item over the preview in DIPs, the export
// draws it into a transparent frame of the output size in pixels and saves it as PNG; ffmpeg overlays those frames
// (one concat list per text track, transparent between the items). The layout depends only on the frame size, so what
// you see is what you get - every Windows font, emoji and script included, no font files for ffmpeg to find.
#include "edit/edit_av.h"
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <map>

namespace glimpse::edit::av {

// ================================================================================================ styles
TextLook TextPreset(int style) {
    TextLook l;
    switch (style) {
    case kTextLowerThird:
        l.size = 0.055f; l.bold = true; l.color = 0xFFFFFF; l.box = true; l.boxColor = 0x1B5FDB; l.boxAlpha = 0.9f;
        l.outline = 0; l.align = 0; l.pos = kPosLowerLeft;
        break;
    case kTextCaption:
        l.size = 0.048f; l.bold = false; l.color = 0xFFFFFF; l.box = true; l.boxColor = 0x000000; l.boxAlpha = 0.6f;
        l.outline = 0; l.align = 1; l.pos = kPosBottom;
        break;
    default:   // title
        l.size = 0.1f; l.bold = true; l.color = 0xFFFFFF; l.box = false; l.outline = 0.06f; l.outlineColor = 0x000000;
        l.align = 1; l.pos = kPosMiddle;
        break;
    }
    return l;
}

const wchar_t* TextStyleName(int s) {
    switch (s) {
    case kTextLowerThird: return L"Lower third";
    case kTextCaption: return L"Caption";
    default: return L"Title";
    }
}

const wchar_t* TextPosName(int p) {
    switch (p) {
    case kPosTop: return L"Top";
    case kPosMiddle: return L"Middle";
    case kPosBottom: return L"Bottom";
    case kPosLowerLeft: return L"Lower left";
    case kPosTopLeft: return L"Top left";
    default: return L"Where I put it";
    }
}

void TextAnchor(const TextLook& l, float& ax, float& ay) {
    switch (l.pos) {
    case kPosTop: ax = 0.5f; ay = 0.12f; break;
    case kPosMiddle: ax = 0.5f; ay = 0.5f; break;
    case kPosBottom: ax = 0.5f; ay = 0.87f; break;
    case kPosLowerLeft: ax = 0.06f; ay = 0.8f; break;   // left edge
    case kPosTopLeft: ax = 0.06f; ay = 0.1f; break;     // left edge
    default: ax = l.tx; ay = l.ty; break;
    }
}

// ================================================================================================ layout + drawing
namespace {

struct Layout {
    ComPtr<IDWriteTextLayout> layout;
    float fs = 0, padX = 0, padY = 0;
    D2D1_RECT_F block{};   // box (or the text's own rectangle without a box)
    D2D1_POINT_2F origin{};
};

bool MakeLayout(IDWriteFactory* dw, const TrackItem& it, const D2D1_RECT_F& frame, Layout& L) {
    const TextLook& tl = it.tl;
    float W = frame.right - frame.left, H = frame.bottom - frame.top;
    if (W < 2 || H < 2 || !dw) return false;
    L.fs = std::max(4.f, std::clamp(tl.size, 0.01f, 0.5f) * H);
    ComPtr<IDWriteTextFormat> fmt;
    std::wstring font = tl.font.empty() ? std::wstring(L"Segoe UI") : tl.font;
    if (FAILED(dw->CreateTextFormat(font.c_str(), nullptr, tl.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                    tl.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, L.fs, L"", &fmt)))
        return false;
    fmt->SetTextAlignment(tl.align == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING : tl.align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    std::wstring text = it.text.empty() ? std::wstring(L" ") : it.text;
    float maxW = W * 0.9f;
    if (FAILED(dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt.Get(), maxW, H, &L.layout))) return false;
    DWRITE_TEXT_METRICS m{};
    L.layout->GetMetrics(&m);
    // shrink the layout box to the text so the alignment works inside the block
    float tw = std::max(m.widthIncludingTrailingWhitespace, m.width);
    L.layout->SetMaxWidth(std::max(1.f, std::ceil(tw) + 1));
    L.layout->GetMetrics(&m);
    tw = std::ceil(std::max(m.widthIncludingTrailingWhitespace, m.width)) + 1;
    float th = std::ceil(m.height);
    float ol = tl.outline > 0 ? tl.outline * L.fs : 0;
    L.padX = tl.box ? L.fs * 0.35f : ol;
    L.padY = tl.box ? L.fs * 0.18f : ol;
    float bw = tw + 2 * L.padX, bh = th + 2 * L.padY;
    float ax, ay;
    TextAnchor(tl, ax, ay);
    float x0;
    if (tl.pos == kPosLowerLeft || tl.pos == kPosTopLeft) x0 = frame.left + ax * W;
    else x0 = frame.left + ax * W - bw / 2;
    float y0 = frame.top + ay * H - bh / 2;
    x0 = std::clamp(x0, frame.left, std::max(frame.left, frame.right - bw));
    y0 = std::clamp(y0, frame.top, std::max(frame.top, frame.bottom - bh));
    L.block = {x0, y0, x0 + bw, y0 + bh};
    L.origin = {x0 + L.padX, y0 + L.padY};
    return true;
}

D2D1_COLOR_F Col(uint32_t rgb, float a) { return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a); }

} // namespace

D2D1_RECT_F MeasureTextItem(IDWriteFactory* dw, const TrackItem& it, const D2D1_RECT_F& frame) {
    Layout L;
    if (!MakeLayout(dw, it, frame, L)) return {};
    return L.block;
}

// Box, outline and letters at full strength.
static void DrawTextBody(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const TextLook& tl, const std::wstring& text, const Layout& L) {
    if (tl.box && tl.boxAlpha > 0) {
        br->SetColor(Col(tl.boxColor, std::clamp(tl.boxAlpha, 0.f, 1.f)));
        float r = L.fs * 0.18f;
        dc->FillRoundedRectangle({L.block, r, r}, br);
    }
    if (text.empty()) return;
    if (tl.outline > 0) {
        // outline: the text in the outline colour around the glyphs, then the fill on top - simple and
        // identical in the export (no geometry of our own)
        float ow = std::max(1.f, tl.outline * L.fs);
        br->SetColor(Col(tl.outlineColor, 1));
        const int steps = ow < 4 ? 12 : ow < 12 ? 24 : 48;   // a wide outline needs more to stay round
        for (int k = 0; k < steps; ++k) {
            float a = k * 6.2831853f / steps;
            dc->DrawTextLayout({L.origin.x + std::cos(a) * ow, L.origin.y + std::sin(a) * ow}, L.layout.Get(), br, D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }
    br->SetColor(Col(tl.color, 1));
    dc->DrawTextLayout(L.origin, L.layout.Get(), br, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

D2D1_RECT_F DrawTextItem(ID2D1DeviceContext* dc, IDWriteFactory* dw, const TrackItem& it, const D2D1_RECT_F& frame, float alpha) {
    Layout L;
    if (!dc || !MakeLayout(dw, it, frame, L)) return {};
    alpha = std::clamp(alpha, 0.f, 1.f);
    if (alpha <= 0) return L.block;
    const TextLook& tl = it.tl;
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(dc->CreateSolidColorBrush(Col(tl.color, 1), &br))) return L.block;
    // Opacity and fades apply to the whole text at once: an outline must not show through the letters.
    const bool layer = alpha < 0.999f;
    if (layer) dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), alpha), nullptr);
    if (tl.shadow > 0 && (!it.text.empty() || tl.box)) {
        // A blurred copy of the text in black, a little to the lower right. Sizes follow the font, so every resolution looks alike.
        ComPtr<ID2D1CommandList> list;
        ComPtr<ID2D1Effect> fx;
        ComPtr<ID2D1Image> target;
        if (SUCCEEDED(dc->CreateCommandList(&list)) && SUCCEEDED(dc->CreateEffect(CLSID_D2D1Shadow, &fx))) {
            D2D1_MATRIX_3X2_F m;
            dc->GetTransform(&m);
            ComPtr<ID2D1DeviceContext> rec;
            ComPtr<ID2D1Device> dev;
            dc->GetDevice(&dev);
            if (dev && SUCCEEDED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &rec))) {
                float dx, dy;
                dc->GetDpi(&dx, &dy);
                rec->SetDpi(dx, dy);
                rec->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                rec->SetTarget(list.Get());
                rec->BeginDraw();
                DrawTextBody(rec.Get(), br.Get(), tl, it.text, L);
                bool ok = SUCCEEDED(rec->EndDraw());
                rec->SetTarget(nullptr);
                if (ok && SUCCEEDED(list->Close())) {
                    float d = std::max(1.f, L.fs * 0.045f);
                    fx->SetInput(0, list.Get());
                    fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, std::max(0.8f, L.fs * 0.045f));
                    fx->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0, 0, 0, std::clamp(tl.shadow, 0.f, 1.f)));
                    dc->DrawImage(fx.Get(), D2D1::Point2F(d, d));
                }
            }
        }
    }
    DrawTextBody(dc, br.Get(), tl, it.text, L);
    if (layer) dc->PopLayer();
    return L.block;
}

// ================================================================================================ export frames
namespace {

bool SavePng(IWICImagingFactory* wic, const std::wstring& path, UINT w, UINT h, const BYTE* bits, UINT stride) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    if (FAILED(wic->CreateStream(&st)) || FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache))) return false;
    if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) return false;
    fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;   // straight alpha in the file
    fr->SetPixelFormat(&pf);
    ComPtr<IWICBitmap> src;
    if (FAILED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, stride, stride * h, const_cast<BYTE*>(bits), &src))) return false;
    ComPtr<IWICFormatConverter> cv;
    if (FAILED(wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    WICRect all{0, 0, (INT)w, (INT)h};
    if (FAILED(fr->WriteSource(cv.Get(), &all))) return false;
    return SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}

std::string Utf8Path(const std::wstring& p) { return detail::ConcatPath(p); }

} // namespace

bool RenderTextTracks(const Edits& e, int w, int h, double total, IDWriteFactory* dw, const std::wstring& dir,
                      std::vector<TextTrackInput>& out, std::wstring& err, const std::function<bool()>& cancelled) {
    out.clear();
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct CoGuard { HRESULT hr; ~CoGuard() { if (SUCCEEDED(hr)) CoUninitialize(); } } guard{co};
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"no WIC"; return false; }
    EditorWindow::OffscreenDevice dev;
    if (!dev.Create()) { err = L"no Direct2D device for the text"; return false; }
    w = std::max(2, w); h = std::max(2, h);
    if ((UINT)std::max(w, h) > dev.maxBitmap) { err = L"the picture is too big to draw text on"; return false; }
    auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1Bitmap1> target, cpu;
    if (FAILED(dev.dc->CreateBitmap({(UINT32)w, (UINT32)h}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf), &target)) ||
        FAILED(dev.dc->CreateBitmap({(UINT32)w, (UINT32)h}, nullptr, 0,
                                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf), &cpu))) {
        err = L"couldn't make a frame for the text";
        return false;
    }
    dev.dc->SetTarget(target.Get());
    dev.dc->SetDpi(96, 96);
    dev.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);   // transparent target: no ClearType
    auto frame = [&](const TrackItem* it, const std::wstring& path) {
        dev.dc->BeginDraw();
        dev.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        if (it) DrawTextItem(dev.dc.Get(), dw, *it, {0, 0, (float)w, (float)h}, TextOpacity(*it, e.tr));
        if (FAILED(dev.dc->EndDraw())) return false;
        D2D1_POINT_2U o{0, 0};
        D2D1_RECT_U src{0, 0, (UINT32)w, (UINT32)h};
        D2D1_MAPPED_RECT mr{};
        if (FAILED(cpu->CopyFromBitmap(&o, target.Get(), &src)) || FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &mr))) return false;
        bool ok = SavePng(wic.Get(), path, w, h, mr.bits, mr.pitch);
        cpu->Unmap();
        return ok;
    };
    std::wstring blank = dir + L"\\blank.png";
    bool blankMade = false;
    int made = 0;
    for (size_t k = 0; k < e.tr.tracks.size(); ++k) {
        const Track& tk = e.tr.tracks[k];
        if (!tk.text || tk.off) continue;
        struct P { double at, dur; int item; };
        std::vector<P> pieces;
        for (size_t i = 0; i < e.tr.items.size(); ++i) {
            const TrackItem& it = e.tr.items[i];
            if (it.track != (int)k || !it.IsText() || it.text.empty()) continue;
            for (const Piece& p : ItemPieces(e, it, (int)i)) pieces.push_back({p.out, p.dur, (int)i});
        }
        if (pieces.empty()) continue;
        std::sort(pieces.begin(), pieces.end(), [](const P& a, const P& b) { return a.at < b.at; });
        if (!blankMade) { if (!frame(nullptr, blank)) { err = L"couldn't write the text frames"; return false; } blankMade = true; }
        std::map<int, std::wstring> pngOf;
        std::string list = "ffconcat version 1.0\n";
        double t = 0;
        auto entry = [&](const std::wstring& f, double d) {
            if (d < 0.0005) return;
            list += "file " + Utf8Path(f) + "\nduration " + WideToUtf8(Fmt(d, 6)) + "\n";
        };
        for (auto& p : pieces) {
            if (cancelled && cancelled()) return false;
            double at = std::max(p.at, t);
            double end = std::min(total, p.at + p.dur);
            if (end <= at + 0.0005) continue;
            entry(blank, at - t);
            auto f = pngOf.find(p.item);
            if (f == pngOf.end()) {
                std::wstring png = dir + Format(L"\\t%zu-%d.png", k, p.item);
                if (!frame(&e.tr.items[p.item], png)) { err = L"couldn't write the text frames"; return false; }
                f = pngOf.emplace(p.item, png).first;
                ++made;
            }
            entry(f->second, end - at);
            t = end;
        }
        entry(blank, std::max(0.04, total - t + 1.0));
        list += "file " + Utf8Path(blank) + "\n";   // the concat demuxer ignores the last entry's duration
        TextTrackInput ti;
        ti.list = dir + Format(L"\\track%zu.txt", k);
        if (!detail::WriteTextFile(ti.list, list)) { err = L"couldn't write a temporary file"; return false; }
        out.push_back(ti);
    }
    Log(L"edit.av: %d text frame(s) drawn at %d x %d", made, w, h);
    return true;
}

// ================================================================================================ subtitles
namespace {

bool ParseTime(const std::string& s, double& t) {
    // [hh:]mm:ss[,.]mmm
    int parts[4] = {0, 0, 0, 0}, n = 0;
    size_t i = 0;
    std::vector<int> fields;
    std::string cur;
    int frac = 0, fracDigits = 0;
    bool inFrac = false;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            if (inFrac) { if (fracDigits < 3) { frac = frac * 10 + (c - '0'); ++fracDigits; } }
            else cur += c;
        } else if (c == ':' && !inFrac) { if (cur.empty()) return false; fields.push_back(atoi(cur.c_str())); cur.clear(); }
        else if ((c == ',' || c == '.') && !inFrac) { if (cur.empty()) return false; fields.push_back(atoi(cur.c_str())); cur.clear(); inFrac = true; }
        else break;
    }
    if (!inFrac && !cur.empty()) fields.push_back(atoi(cur.c_str()));
    (void)parts; (void)n;
    while (fracDigits < 3 && fracDigits > 0) { frac *= 10; ++fracDigits; }
    if (fields.size() == 3) t = fields[0] * 3600.0 + fields[1] * 60.0 + fields[2];
    else if (fields.size() == 2) t = fields[0] * 60.0 + fields[1];
    else return false;
    t += frac / 1000.0;
    return true;
}

std::string StripTags(const std::string& s) {
    static const std::pair<const char*, const char*> entities[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&nbsp;", " "}, {"&amp;", "&"}};   // VTT
    std::string r;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '<' && i + 1 < s.size()) {   // <i>, </font>, <c.loud>, <00:00:01.000> - but not "I <3 you" or "a < b"
            char n = s[i + 1];
            size_t e = s.find_first_of("<>", i + 1);
            bool tag = n == '/' || (n >= 'a' && n <= 'z') || (n >= 'A' && n <= 'Z') || (n >= '0' && n <= '9' && s.find(':', i) < e);
            if (tag && e != std::string::npos && s[e] == '>') { i = e; continue; }
        }
        if (c == '{' && i + 1 < s.size() && s[i + 1] == '\\') { size_t e = s.find('}', i); if (e != std::string::npos) { i = e; continue; } }
        bool done = false;
        if (c == '&') for (auto& [from, to] : entities) if (s.compare(i, strlen(from), from) == 0) { r += to; i += strlen(from) - 1; done = true; break; }
        if (!done) r += c;
    }
    return r;
}

// Subtitle files come in every encoding: UTF-8, UTF-16 with a byte order mark, or the system's code page.
std::string ToUtf8(const std::string& in) {
    auto byte = [&](size_t i) { return (unsigned char)in[i]; };
    if (in.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF) return in.substr(3);
    if (in.size() >= 2 && ((byte(0) == 0xFF && byte(1) == 0xFE) || (byte(0) == 0xFE && byte(1) == 0xFF))) {
        size_t lo = byte(0) == 0xFF ? 0 : 1;
        std::wstring w;
        for (size_t i = 2; i + 1 < in.size(); i += 2) w += wchar_t(byte(i + lo) | (byte(i + 1 - lo) << 8));
        return WideToUtf8(w);
    }
    if (in.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), (int)in.size(), nullptr, 0) > 0) return in;
    std::wstring w(in.size(), L'\0');
    w.resize(std::max(0, MultiByteToWideChar(AnsiCodePage(), 0, in.data(), (int)in.size(), w.data(), (int)w.size())));
    return WideToUtf8(w);
}

} // namespace

bool ParseSubtitles(const std::string& in, std::vector<SubLine>& out) {
    out.clear();
    std::string s = ToUtf8(in);
    std::vector<std::string> lines;
    size_t p = 0;
    while (p <= s.size()) {
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        std::string l = s.substr(p, e - p);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
        p = e + 1;
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        size_t arrow = l.find("-->");
        if (arrow == std::string::npos) continue;
        std::string a = l.substr(0, arrow), b = l.substr(arrow + 3);
        a.erase(0, a.find_first_not_of(" \t"));
        b.erase(0, b.find_first_not_of(" \t"));
        SubLine sl;
        if (!ParseTime(a, sl.start) || !ParseTime(b, sl.end) || sl.end <= sl.start) continue;
        std::string text;
        size_t j = i + 1;
        for (; j < lines.size() && !lines[j].empty(); ++j) {
            if (lines[j].find("-->") != std::string::npos) break;
            if (!text.empty()) text += "\n";
            text += StripTags(lines[j]);
        }
        i = j - 1;
        sl.text = Utf8ToWide(text.c_str());
        if (!sl.text.empty()) out.push_back(sl);
    }
    std::stable_sort(out.begin(), out.end(), [](const SubLine& x, const SubLine& y) { return x.start < y.start; });
    return !out.empty();
}

std::string WriteSrt(const std::vector<SubLine>& lines) {
    auto ts = [](double t) {
        long long ms = std::llround(std::max(0.0, t) * 1000);
        char b[32];
        snprintf(b, sizeof b, "%02lld:%02lld:%02lld,%03lld", ms / 3600000, (ms / 60000) % 60, (ms / 1000) % 60, ms % 1000);
        return std::string(b);
    };
    std::string r;
    int n = 0;
    for (auto& l : lines) {
        r += std::to_string(++n) + "\r\n" + ts(l.start) + " --> " + ts(l.end) + "\r\n";
        std::string t = WideToUtf8(l.text);
        std::string o;
        for (char c : t) {   // an empty row would end the subtitle there
            if (c == '\n') { if (!o.empty() && o.back() != '\n') o += "\r\n"; }
            else if (c != '\r') o += c;
        }
        while (!o.empty() && (o.back() == '\n' || o.back() == '\r')) o.pop_back();
        r += o + "\r\n\r\n";
    }
    return r;
}

} // namespace glimpse::edit::av
