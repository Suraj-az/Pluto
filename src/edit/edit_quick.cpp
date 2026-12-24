// Pluto - quick actions without a window: pictures (convert / resize / compress / strip / rotate) through the image
// editor's full-resolution pipeline, page ranges, output names, and the "quick:" test step. PDF actions live in
// edit_pdf.cpp (next to the PDF editor's writer), subtitles in edit_subs.cpp. Contracts: edit_quick.h.
#include "edit/edit_quick.h"
#include "edit/edit_av.h"
#include "edit/edit_image.h"
#include <algorithm>
#include <cmath>
#include <thread>

namespace glimpse::edit {

std::wstring QuickOutputPath(const std::wstring& inPath, const std::wstring& what, const std::wstring& ext) {
    return av::QuickOutputPath(inPath, what, ext);
}

bool ParsePageRanges(const std::wstring& text, int pages, std::vector<std::pair<int, int>>& out, std::wstring& err) {
    out.clear();
    std::wstring t = text;
    for (auto& c : t) if (c == L';') c = L',';
    size_t p = 0;
    while (p <= t.size()) {
        size_t e = t.find(L',', p);
        std::wstring tok = t.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        p = e == std::wstring::npos ? t.size() + 1 : e + 1;
        tok.erase(std::remove_if(tok.begin(), tok.end(), iswspace), tok.end());
        if (tok.empty()) continue;
        for (auto& c : tok) if (c == L'\x2013' || c == L'\x2014') c = L'-';   // en / em dash typed in a document
        size_t dash = tok.find(L'-');
        auto num = [&](const std::wstring& s, int def, int& v) {
            if (s.empty()) { v = def; return true; }
            if (!std::all_of(s.begin(), s.end(), iswdigit) || s.size() > 6) return false;
            v = _wtoi(s.c_str());
            return true;
        };
        int a = 0, b = 0;
        bool ok = dash == std::wstring::npos ? num(tok, 0, a) && (b = a, a > 0)
                                             : num(tok.substr(0, dash), 1, a) && num(tok.substr(dash + 1), pages, b);
        if (!ok) { err = L"\"" + tok + L"\" isn't a page or a range like 1-3"; return false; }
        for (int v : {a, b})
            if (v < 1 || v > pages) { err = Format(L"page %d doesn't exist - the PDF has %d page%s", v, pages, pages == 1 ? L"" : L"s"); return false; }
        if (a > b) { err = Format(L"%d-%d goes backwards", a, b); return false; }
        out.push_back({a, b});
    }
    if (out.empty()) { err = L"no pages given (example: 1-3, 5, 8-)"; return false; }
    return true;
}

// ================================================================================================ images
namespace {
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// Where `out` is written until it's complete: never a file that is already there.
std::wstring PartName(const std::wstring& out) {
    std::wstring p = out + L".part";
    for (int n = 2; Exists(p); ++n) p = out + Format(L".%d.part", n);
    return p;
}

std::wstring NormExt(std::wstring e) {
    e = ToLower(e);
    if (!e.empty() && e[0] == L'.') e.erase(0, 1);
    if (e == L"jpeg" || e == L"jpe" || e == L"jfif") e = L"jpg";
    if (e == L"tiff") e = L"tif";
    return e;
}

std::wstring ExtFor(const std::wstring& in, const QuickImageOptions& o, bool alpha) {
    if (!o.format.empty()) return NormExt(o.format);
    std::wstring e = ExtOf(in);
    if (img::EncoderForExt(e) >= 0) return e;
    return alpha ? L"png" : L"jpg";
}

// EXIF orientation after `quarter` clockwise turns of the picture as shown.
UINT TurnedOrientation(UINT orient, int quarter) {
    static const int L[9][4] = {{1, 0, 0, 1}, {1, 0, 0, 1}, {-1, 0, 0, 1}, {-1, 0, 0, -1}, {1, 0, 0, -1},
                                {0, 1, 1, 0}, {0, 1, -1, 0}, {0, -1, -1, 0}, {0, -1, 1, 0}};   // raw -> upright (row vectors)
    int m[4] = {L[orient][0], L[orient][1], L[orient][2], L[orient][3]};
    for (int q = 0; q < ((quarter % 4) + 4) % 4; ++q) {   // * (0, 1, -1, 0): one turn clockwise
        int r[4] = {-m[1], m[0], -m[3], m[2]};
        memcpy(m, r, sizeof r);
    }
    for (UINT k = 1; k <= 8; ++k) if (!memcmp(m, L[k], sizeof m)) return k;
    return 1;
}

// Lossless JPEG rotation: only the EXIF orientation changes (every viewer that matters applies it). Works when the
// file has an orientation tag, or no EXIF at all (a minimal EXIF block is added); false = re-encode instead.
bool RotateJpegLossless(const std::wstring& in, int quarter, const std::wstring& out, std::wstring& err) {
    std::string b;
    {
        HANDLE f = CreateFileW(in.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER sz{};
        if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz) || sz.QuadPart > (1ll << 30)) { if (f != INVALID_HANDLE_VALUE) CloseHandle(f); return false; }
        b.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        bool ok = ReadFile(f, b.data(), (DWORD)b.size(), &got, nullptr) && got == b.size();
        CloseHandle(f);
        if (!ok) return false;
    }
    auto u8 = [&](size_t i) { return (unsigned)(unsigned char)b[i]; };
    if (b.size() < 4 || u8(0) != 0xFF || u8(1) != 0xD8) return false;
    size_t p = 2, afterApp0 = 2;
    bool exif = false, patched = false;
    while (p + 4 <= b.size() && u8(p) == 0xFF) {
        unsigned marker = u8(p + 1);
        if (marker == 0xDA || marker == 0xD9) break;
        size_t len = (u8(p + 2) << 8) | u8(p + 3);
        if (len < 2 || p + 2 + len > b.size()) return false;
        if (marker == 0xE0 && p == 2) afterApp0 = p + 2 + len;
        if (marker == 0xE1 && len >= 16 && b.compare(p + 4, 6, std::string("Exif\0\0", 6)) == 0) {
            exif = true;
            size_t t = p + 10, end = p + 2 + len;
            bool le = b[t] == 'I';
            auto rd16 = [&](size_t i) { return le ? (u8(i) | u8(i + 1) << 8) : (u8(i) << 8 | u8(i + 1)); };
            auto rd32 = [&](size_t i) { return le ? (uint32_t)(u8(i) | u8(i + 1) << 8 | u8(i + 2) << 16 | u8(i + 3) << 24)
                                                  : (uint32_t)(u8(i) << 24 | u8(i + 1) << 16 | u8(i + 2) << 8 | u8(i + 3)); };
            size_t ifd = t + rd32(t + 4);
            if (ifd + 2 > end) return false;
            unsigned n = rd16(ifd);
            for (unsigned i = 0; i < n && ifd + 2 + 12 * (i + 1) <= end; ++i) {
                size_t e = ifd + 2 + 12 * i;
                if (rd16(e) != 0x0112 || rd16(e + 2) != 3) continue;
                UINT o = rd16(e + 8);
                UINT no = TurnedOrientation(o >= 1 && o <= 8 ? o : 1, quarter);
                if (le) { b[e + 8] = (char)no; b[e + 9] = 0; } else { b[e + 8] = 0; b[e + 9] = (char)no; }
                patched = true;
            }
            break;
        }
        p += 2 + len;
    }
    if (!patched) {
        if (exif) return false;   // EXIF without an orientation tag: adding one means rewriting its offsets
        UINT no = TurnedOrientation(1, quarter);
        const char app1[] = {'\xFF', '\xE1', 0, 34, 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 0x2A, 0, 0, 0, 8,
                             0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, (char)no, 0, 0, 0, 0, 0, 0};
        b.insert(afterApp0, app1, sizeof app1);
    }
    std::wstring part = PartName(out);
    HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wrote = 0;
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, b.data(), (DWORD)b.size(), &wrote, nullptr) && wrote == b.size();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (!ok || !MoveFileExW(part.c_str(), out.c_str(), 0)) { DeleteFileW(part.c_str()); err = L"couldn't write " + NameOf(out); return false; }
    return true;
}
} // namespace

std::wstring QuickImageExtension(const std::wstring& in, const QuickImageOptions& o) {
    ComInit com;
    bool alpha = false;
    if (o.format.empty()) {
        ComPtr<IWICImagingFactory> wic;
        img::Loaded L;
        std::wstring e;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            img::ProbeImage(wic.Get(), in, L, e))
            alpha = L.src.alpha;
    }
    return ExtFor(in, o, alpha);
}

unsigned QuickImageFrames(const std::wstring& in) {
    ComInit com;
    ComPtr<IWICImagingFactory> wic;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ? img::FrameCount(wic.Get(), in) : 1;
}

bool QuickImage(const std::wstring& in, const QuickImageOptions& o, const std::wstring& out, Job& job, std::wstring& err,
                std::wstring* info) {
    ComInit com;
    if (Exists(out)) { err = NameOf(out) + L" already exists"; return false; }
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) { err = L"Windows Imaging isn't available"; return false; }
    job.Progress(0, L"Reading " + NameOf(in));
    std::wstring src = in, decoded, e;
    img::Loaded L;
    if (!img::ProbeImage(wic.Get(), in, L, e)) {
        // Windows can't decode it (EXR, TGA, PSD, ...): ffmpeg turns it into a 16-bit PNG first, like the editor does.
        std::wstring e2;
        if (!img::DecodeViaFfmpeg(in, decoded, e2, [&job] { return job.Cancelled(); })) {
            err = job.Cancelled() ? L"cancelled" : NameOf(in) + L" can't be read: " + e2;
            return false;
        }
        src = decoded;
        if (!img::ProbeImage(wic.Get(), src, L, err)) { DeleteFileW(decoded.c_str()); return false; }
    }
    struct Cleanup { std::wstring p; ~Cleanup() { if (!p.empty()) DeleteFileW(p.c_str()); } } cleanup{decoded};
    if (o.maxPixels && uint64_t(L.src.rawW) * L.src.rawH > o.maxPixels) { err = L"Image exceeds the share-copy pixel limit."; return false; }
    std::wstring ext = ExtFor(in, o, L.src.alpha);
    int enc = img::EncoderForExt(ext);
    if (enc < 0) { err = L"Pluto can't write ." + ext + L" pictures"; return false; }
    int quarter = ((o.rotate % 4) + 4) % 4;
    // Rotation only, JPEG to JPEG: lossless through the EXIF orientation.
    bool onlyRotate = quarter && o.scale <= 0 && o.longSide <= 0 && !o.fitBytes && !o.strip && o.author.empty() && o.copyright.empty() &&
                      o.quality <= 0 && L.format == L"JPEG" && ext == L"jpg" && decoded.empty();
    if (onlyRotate && RotateJpegLossless(in, quarter, out, err)) {
        if (info) *info = L"rotated without re-encoding";
        job.Progress(1, L"Done");
        return true;
    }
    if (!err.empty() && Exists(out)) return false;
    err.clear();
    img::SaveJob j;
    j.srcPath = src;
    j.src = L.src;
    j.st.g.quarter = quarter;
    float W = (float)L.src.W0(), H = (float)L.src.H0(), s = 1;
    if (o.scale > 0) s = o.scale;
    if (o.longSide > 0) s = std::min(s, std::min(1.f, o.longSide / std::max(W, H)));   // never enlarges
    j.st.g.sx = j.st.g.sy = std::clamp(s, 0.001f, 4.f);
    j.encoder = enc;
    int srcQ = L.jpegQuality > 0 ? std::clamp(L.jpegQuality, 60, 100) : 92;
    if (onlyRotate) srcQ = L.jpegQuality > 0 ? std::clamp(L.jpegQuality, 85, 100) : 95;   // re-encoded rotation: stay close to the original
    j.quality = o.quality > 0 ? std::clamp(o.quality, 1, 100) : srcQ;
    j.fitBytes = img::Encoders()[enc].quality ? o.fitBytes : 0;
    if (o.fitBytes && !j.fitBytes) { err = L"." + ext + L" has no quality setting to fit a size - choose JPEG, WebP or AVIF"; return false; }
    j.stripPrivate = o.strip;
    j.author = o.author;
    j.copyright = o.copyright;
    j.result = std::make_shared<std::wstring>();
    std::wstring part = PartName(out);
    j.outPath = part;
    if (!img::SaveFullResolution(wic.Get(), j, job, err)) {
        DeleteFileW(part.c_str());
        if (job.Cancelled()) err = L"cancelled";
        return false;
    }
    if (!MoveFileExW(part.c_str(), out.c_str(), 0)) { DeleteFileW(part.c_str()); err = L"couldn't write " + NameOf(out); return false; }
    if (info) {
        D2D1_SIZE_U sz = img::OutSize(j.src, j.st.g);
        *info = j.result->empty() ? Format(L"%u × %u", sz.width, sz.height) : *j.result;
    }
    return true;
}

// ================================================================================================ test step
// quick:<action>|arg|arg...  (PLUTO_EDIT_TEST scripts; runs on a worker like the job process, the UI waits)
//   image|<in>|<out>|format=webp,q=70,fit=200(KB),scale=0.5,long=1080,rot=1,strip=1,author=..,copyright=..
//   img2pdf|<out>|a4=1 or a4=0|<in>|<in>...      pdfmerge|<out>|<in>|<in>...      pdfsplit|<in>|<outDir>|every=2 or ranges=1-3,5
//   pdfrotate|<in>|<out>|<quarter>      pdfstrip|<in>|<out>      pdfpng|<in>|<outDir>|<dpi>
//   subshift|<in>|<out>|<seconds>       subconvert|<in>|<out>      ranges|<text>|<pages>      name|<in>|<what>|<ext>
std::wstring QuickTestCommand(const std::wstring& cmd) {
    std::vector<std::wstring> a;
    size_t p = 0;
    for (;;) {
        size_t e = cmd.find(L'|', p);
        a.push_back(cmd.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p));
        if (e == std::wstring::npos) break;
        p = e + 1;
    }
    auto arg = [&](size_t i) { return i < a.size() ? a[i] : std::wstring(); };
    std::wstring act = arg(0), err, info;
    bool expectError = !act.empty() && act[0] == L'!';   // quick:!pdfsplit|... = this must fail (tests the error text)
    if (expectError) act.erase(0, 1);
    if (act == L"ranges") {
        std::vector<std::pair<int, int>> r;
        if (!ParsePageRanges(arg(1), _wtoi(arg(2).c_str()), r, err)) return (expectError ? L"PASS ranges error: " : L"FAIL ranges error: ") + err;
        if (expectError) return L"FAIL expected an error";
        std::wstring s = L"ranges";
        for (auto [x, y] : r) s += Format(L" %d-%d", x, y);
        return s;
    }
    if (act == L"name") return L"name " + QuickOutputPath(arg(1), arg(2), arg(3));
    bool ok = false;
    std::vector<std::wstring> outs;
    Job job;
    double t0 = NowMs();
    std::thread th([&] {
        if (act == L"image") {
            QuickImageOptions o;
            std::wstring opts = arg(3) + L",";
            for (size_t q = 0, c; (c = opts.find(L',', q)) != std::wstring::npos; q = c + 1) {
                std::wstring kv = opts.substr(q, c - q), k = kv.substr(0, kv.find(L'=')), v = kv.find(L'=') == std::wstring::npos ? L"" : kv.substr(kv.find(L'=') + 1);
                if (k == L"format") o.format = v; else if (k == L"q") o.quality = _wtoi(v.c_str());
                else if (k == L"fit") o.fitBytes = uint64_t(_wtoi(v.c_str())) * 1024; else if (k == L"scale") o.scale = (float)_wtof(v.c_str());
                else if (k == L"long") o.longSide = _wtoi(v.c_str()); else if (k == L"rot") o.rotate = _wtoi(v.c_str());
                else if (k == L"strip") o.strip = v == L"1"; else if (k == L"author") o.author = v; else if (k == L"copyright") o.copyright = v;
            }
            ok = QuickImage(arg(1), o, arg(2), job, err, &info);
        } else if (act == L"img2pdf") {
            ImagesToPdfOptions o;
            o.a4 = arg(2) != L"a4=0";
            ok = ImagesToPdf(std::vector<std::wstring>(a.begin() + std::min<size_t>(3, a.size()), a.end()), arg(1), o, job, err);
        } else if (act == L"pdfmerge") {
            ok = PdfMerge(std::vector<std::wstring>(a.begin() + std::min<size_t>(2, a.size()), a.end()), arg(1), job, err);
        } else if (act == L"pdfsplit") {
            PdfSplitSpec s;
            std::wstring spec = arg(3);
            if (spec.rfind(L"every=", 0) == 0) s.every = _wtoi(spec.c_str() + 6);
            else if (spec.rfind(L"ranges=", 0) == 0) s.ranges = spec.substr(7);
            ok = PdfSplit(arg(1), s, arg(2), outs, job, err);
        } else if (act == L"pdfrotate") ok = PdfRotate(arg(1), _wtoi(arg(3).c_str()), arg(2), job, err);
        else if (act == L"pdfstrip") ok = PdfRemoveMetadata(arg(1), arg(2), job, err);
        else if (act == L"pdfpng") ok = PdfToPng(arg(1), _wtoi(arg(3).c_str()), arg(2), outs, job, err);
        else if (act == L"subshift") ok = SubtitlesShift(arg(1), _wtof(arg(3).c_str()), arg(2), job, err);
        else if (act == L"subconvert") ok = SubtitlesConvert(arg(1), arg(2), job, err);
        else err = L"unknown quick action " + act;
    });
    th.join();
    std::wstring r = Format(L"%s %s in %.0f ms", ok ? L"ok" : L"FAIL", act.c_str(), NowMs() - t0);
    if (!info.empty()) r += L" · " + info;
    for (auto& o : outs) r += L" | " + NameOf(o);
    if (!ok) r += L": " + err;
    if (expectError) return ok ? L"FAIL expected an error from " + act : L"PASS error as expected (" + err + L")";
    return r;
}

} // namespace glimpse::edit
