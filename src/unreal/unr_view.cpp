// Pluto "unreal" module - the previewer for .uasset / .umap, its info panel, right-click items and Explorer thumbnails.
//
// Texture2D (and other textures with a source picture): the imported picture decoded at display size on a worker, shown
// in the image module's zoom view (wheel / drag / pill; decoded again at full size when zoomed in). Everything else, and
// textures whose source can't be read here (Oodle, virtualized): the thumbnail the editor saved in the file (at most 2x
// enlarged) or a type tile, with a card: asset name, class, engine version, size, references. SoundWave: "Play" writes the
// imported WAV to %TEMP%\Pluto\preview and opens it as a sub-preview (media module); Backspace comes back.
#include "unreal/unr_package.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/registry.h"
#include "core/thumbs.h"
#include "core/util.h"
#include "image/img_common.h"
#include "ui/ui.h"
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <mutex>

namespace glimpse {
namespace {

using namespace unr;
namespace Tok = ui::Tok;

std::wstring W(const std::string& s) { return Utf8ToWide(s.c_str(), s.size()); }

constexpr uint64_t kMaxPayload = uint64_t(128) << 20;   // automatic preview payload

// ---------------------------------------------------------------- decoding (worker threads)
// PNG / JPEG bytes -> PBGRA bitmap fitted into (maxW, maxH), never enlarged.
ComPtr<IWICBitmap> DecodeEncoded(IWICImagingFactory* wic, const std::vector<uint8_t>& bytes, UINT maxW, UINT maxH, UINT* natW = nullptr,
                                 UINT* natH = nullptr) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (bytes.empty() || bytes.size() > 0xFFFFFFFFu || FAILED(wic->CreateStream(&st)) ||
        FAILED(st->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), DWORD(bytes.size()))) ||
        FAILED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)))
        return nullptr;
    UINT w = 0, h = 0;
    if (FAILED(fr->GetSize(&w, &h)) || !w || !h) return nullptr;
    if (natW) *natW = w;
    if (natH) *natH = h;
    UINT tw, th;
    img::FitInto(w, h, maxW, maxH, tw, th);
    ComPtr<IWICBitmapSource> src = fr;
    ComPtr<IWICBitmapScaler> sc;
    if (tw != w || th != h) {
        if (FAILED(wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(fr.Get(), tw, th, WICBitmapInterpolationModeFant))) return nullptr;
        src = sc;
    }
    ComPtr<IWICFormatConverter> cv;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(wic->CreateBitmapFromSource(cv.Get(), WICBitmapCacheOnLoad, &bmp)))
        return nullptr;
    return bmp;
}

// The texture's source picture fitted into (maxW, maxH).
ComPtr<IWICBitmap> DecodeTexture(IWICImagingFactory* wic, Source& src, const TextureInfo& t, UINT maxW, UINT maxH,
                                 const std::function<bool()>& cancelled, bool& alpha, std::string& reason, uint64_t limit = kMaxPayload) {
    std::vector<uint8_t> data;
    if (!LoadPayload(src, t.payload, limit, data, reason, cancelled)) return nullptr;
    if (cancelled && cancelled()) return nullptr;
    if (t.png || t.jpeg) {
        auto b = DecodeEncoded(wic, data, maxW, maxH);
        if (!b) reason = t.png ? "damaged PNG source" : "damaged JPEG source";
        alpha = t.png;
        return b;
    }
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    if (!RawToBgra(t, data, int(maxW), int(maxH), px, w, h, alpha)) { reason = "the source picture's data is too short"; return nullptr; }
    data.clear();
    data.shrink_to_fit();
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmapFromMemory(UINT(w), UINT(h), GUID_WICPixelFormat32bppPBGRA, UINT(w) * 4, UINT(px.size()), px.data(), &bmp)))
        return nullptr;
    return bmp;
}

bool IsTextureClass(const std::string& c) { return c.find("Texture") != std::string::npos && c.find("RenderTarget") == std::string::npos; }
bool IsSoundClass(const std::string& c) { return c == "SoundWave"; }

wchar_t GlyphFor(const std::string& c) {
    if (IsTextureClass(c)) return 0xE8B9;                                     // picture
    if (c.find("Mesh") != std::string::npos) return 0xF158;                    // 3D
    if (c.find("Material") != std::string::npos) return 0xE790;                // colour
    if (c.find("Blueprint") != std::string::npos || c.find("Class") != std::string::npos) return 0xE943;   // code
    if (c == "World" || c == "Level" || c == "MapBuildDataRegistry") return 0xE909;                        // globe
    if (c.find("Sound") != std::string::npos || c.find("Audio") != std::string::npos) return 0xE8D6;      // audio
    if (c.find("Table") != std::string::npos || c.find("Curve") != std::string::npos) return 0xE80A;      // grid
    if (c.find("Anim") != std::string::npos) return 0xE805;
    return 0xE8A5;   // document
}

std::wstring TypeLabel(const Package& p) {
    std::string c = p.MainClass();
    if (c == "World") return L"Level";
    return c.empty() ? L"Unreal asset" : W(c);
}

// Distinct packages among the imports (outermost imports are packages).
void CountRefs(const Package& p, int& assets, int& modules) {
    assets = modules = 0;
    for (auto& im : p.imports) {
        if (im.outer != 0 || im.className != "Package") continue;
        if (im.objectName.rfind("/Script/", 0) == 0) ++modules;
        else ++assets;
    }
}

std::wstring Plural(int n, const wchar_t* one, const wchar_t* many) { return Format(L"%d %s", n, n == 1 ? one : many); }

// What the worker found out about the file.
struct Loaded {
    Package pkg;
    std::string err;
    bool hasTexture = false, hasSound = false;
    TextureInfo tex;
    SoundInfo snd;
    WavFacts wav;
    ComPtr<IWICBitmap> picture;   // decoded texture source (texture mode)
    bool alpha = false;
    ComPtr<IWICBitmap> thumb;     // editor thumbnail (card mode)
    int thumbW = 0, thumbH = 0;
    std::string thumbFormat;
    std::string shownReason;      // texture whose source can't be shown: why
};

void Load(IWICImagingFactory* wic, const std::wstring& path, UINT boxW, UINT boxH, UINT thumbPx, const std::function<bool()>& cancelled,
          Loaded& L) {
    auto src = OpenFileSource(path);
    if (!src) { L.err = "can't open the file"; return; }
    if (!ReadPackage(*src, L.pkg, L.err, cancelled)) return;
    std::string cls = L.pkg.MainClass();
    int main = L.pkg.MainExport();
    if (main >= 0 && IsTextureClass(cls)) {
        std::string e;
        L.hasTexture = ReadTextureInfo(*src, L.pkg, main, L.tex, e);
        if (!L.hasTexture) L.shownReason = e;
        else if (!L.tex.reason.empty()) L.shownReason = L.tex.reason;
        else {
            std::string why;
            L.picture = DecodeTexture(wic, *src, L.tex, boxW, boxH, cancelled, L.alpha, why);
            if (!L.picture) L.shownReason = why.empty() ? "the source picture can't be decoded" : why;
        }
    } else if (main >= 0 && IsSoundClass(cls)) {
        std::string e;
        L.hasSound = ReadSoundInfo(*src, L.pkg, main, L.snd, e);
        if (!L.hasSound) L.snd.reason = e;
        if (L.hasSound && L.snd.reason.empty()) {
            // Read the WAV header for the card (the payload itself is loaded again on Play).
            std::vector<uint8_t> d;
            std::string why;
            if (L.snd.payload.size <= (16u << 20) && LoadPayload(*src, L.snd.payload, 32u << 20, d, why, cancelled)) {
                if (!ParseWav(d.data(), d.size(), L.wav) && !SoundToWav(L.snd, d, why)) L.snd.reason = why;
            } else if (!why.empty()) {
                L.snd.reason = why;
            }
        }
    }
    if (cancelled && cancelled()) return;
    if (!L.picture) {
        std::vector<uint8_t> bytes;
        if (ReadThumbnail(*src, L.pkg, bytes, L.thumbW, L.thumbH)) {
            L.thumbFormat = bytes.size() > 3 && bytes[0] == 0x89 && bytes[1] == 'P' ? "PNG" : bytes.size() > 2 && bytes[0] == 0xFF ? "JPEG" : "image";
            L.thumb = DecodeEncoded(wic, bytes, thumbPx, thumbPx);
        }
    }
}

// ---------------------------------------------------------------- info panel
std::vector<InfoSection> BuildSections(const Loaded& L, uint64_t fileSize) {
    const Package& p = L.pkg;
    std::vector<InfoSection> out;
    InfoSection a{L"Asset", {}};
    int main = p.MainExport();
    a.rows.push_back({L"Name", W(p.AssetName())});
    a.rows.push_back({L"Class", TypeLabel(p)});
    if (!p.packageName.empty() && p.packageName != "None") a.rows.push_back({L"Package", W(p.packageName), true});
    if (main >= 0) a.rows.push_back({L"Object path", W(p.PathOf(main + 1)), true});
    // identifiers, flags and counts are for experts: the advanced "Package details" section
    InfoSection pd{L"Package details", {}, true};
    if (p.hasSavedHash) pd.rows.push_back({L"Saved hash", W(HexText(p.savedHash, 20)), true});
    else if (p.hasGuid) pd.rows.push_back({L"GUID", W(GuidText(p.guid)), true});
    if (p.hasPersistentGuid) pd.rows.push_back({L"Persistent GUID", W(GuidText(p.persistentGuid)), true});
    pd.rows.push_back({L"Package flags", W(PackageFlagsText(p.packageFlags))});
    pd.rows.push_back({L"Objects", Format(L"%zu exports, %zu imports, %zu names", p.exports.size(), p.imports.size(), p.names.size())});
    if (L.thumb) a.rows.push_back({L"Thumbnail", Format(L"%d × %d %s", L.thumbW, L.thumbH, W(L.thumbFormat).c_str())});
    else a.rows.push_back({L"Thumbnail", p.thumbs.empty() ? L"None saved" : L"Saved in the file"});
    (void)fileSize;
    out.push_back(std::move(a));

    if (L.hasTexture || IsTextureClass(p.MainClass())) {
        InfoSection t{L"Texture source", {}};
        const TextureInfo& x = L.tex;
        if (L.hasTexture) {
            t.rows.push_back({L"Size", Format(L"%d × %d px", x.sizeX, x.sizeY)});
            t.rows.push_back({L"Format", W(FormatLabel(x.format)) + (x.formatName.empty() ? L"" : L" (" + W(x.formatName) + L")")});
            t.rows.push_back({L"Compression", x.png ? L"PNG" : x.jpeg ? L"JPEG" : x.compression.empty() ? L"None" : W(x.compression)});
            if (x.mips > 1) t.rows.push_back({L"Mips", std::to_wstring(x.mips)});
            if (x.slices > 1) t.rows.push_back({L"Slices", std::to_wstring(x.slices) + (x.cubemap ? L" (cubemap: the first face is shown)" : L" (the first is shown)")});
            if (x.layers > 1) t.rows.push_back({L"Layers", std::to_wstring(x.layers) + L" (the first is shown)"});
            if (x.blocks > 1) t.rows.push_back({L"UDIM blocks", std::to_wstring(x.blocks) + L" (the first is shown)"});
            if (x.payload.kind != Payload::kNone)
                t.rows.push_back({L"Stored", W(x.payload.where) + (x.payload.size && x.payload.kind == Payload::kInFile ? L", " + FormatSize(x.payload.size) : L"")});
            for (auto& kv : x.props) t.rows.push_back({W(kv.first), W(kv.second)});
        }
        t.rows.push_back({L"Shown", L.picture ? L"The source picture" : L.thumb ? L"The editor's thumbnail" : L"Nothing (no thumbnail saved)"});
        if (!L.shownReason.empty()) t.rows.push_back({L"Why", W(L.shownReason)});
        out.push_back(std::move(t));
    }
    if (L.hasSound || IsSoundClass(p.MainClass())) {
        InfoSection s{L"Sound", {}};
        if (L.wav.channels) {
            s.rows.push_back({L"Duration", FormatDuration(L.wav.seconds)});
            s.rows.push_back({L"Channels", std::to_wstring(L.wav.channels)});
            s.rows.push_back({L"Sample rate", Format(L"%d Hz", L.wav.rate)});
            s.rows.push_back({L"Bits", Format(L"%d%s", L.wav.bits, L.wav.format == 3 ? L" float" : L"")});
        }
        if (L.snd.payload.kind != Payload::kNone)
            s.rows.push_back({L"Stored", W(L.snd.payload.where) + (L.snd.payload.kind == Payload::kInFile ? L", " + FormatSize(L.snd.payload.size) : L"")});
        for (auto& kv : L.snd.props)   // the WAV's own facts above are exact; skip the asset's copies of them
            if (!L.wav.channels || (kv.first != "Duration" && kv.first != "NumChannels" && kv.first != "SampleRate"))
                s.rows.push_back({W(kv.first), W(kv.second)});
        if (!L.snd.reason.empty()) s.rows.push_back({L"Can't play", W(L.snd.reason)});
        out.push_back(std::move(s));
    }
    if (const RegistryObject* o = p.MainRegistry(); o && !o->tags.empty()) {
        InfoSection t{L"Asset registry", {}};
        size_t n = 0;
        for (auto& kv : o->tags) {
            if (kv.second.empty() || kv.second.size() > 300) continue;
            if (++n > 30) break;
            t.rows.push_back({W(kv.first), W(kv.second)});
        }
        if (!t.rows.empty()) out.push_back(std::move(t));
    }

    InfoSection e{L"Engine", {}};
    e.rows.push_back({L"Engine", W(p.EngineText())});
    if (!p.savedBy.Empty()) e.rows.push_back({L"Saved by", W(p.savedBy.Text()), true});
    if (!p.compatible.Empty() && p.compatible.Text() != p.savedBy.Text()) e.rows.push_back({L"Compatible with", W(p.compatible.Text()), true});
    if (p.savedBy.changelist & 0x80000000u) e.rows.push_back({L"Build", L"Licensee (custom engine)"});
    if (p.Unversioned()) e.rows.push_back({L"Versions", L"Unversioned (cooked)"});
    for (auto& n : p.notes) e.rows.push_back({L"Note", W(n)});
    out.push_back(std::move(e));
    pd.rows.push_back({L"File version", p.UE5() ? Format(L"UE5 %d, UE4 %d", p.fileUE5, p.fileUE4) : Format(L"UE4 %d", p.fileUE4)});
    if (p.licensee) pd.rows.push_back({L"Licensee version", std::to_wstring(p.licensee)});
    pd.rows.push_back({L"Legacy file version", std::to_wstring(p.legacyVersion)});
    pd.rows.push_back({L"Custom versions", std::to_wstring(p.customVersions.size())});
    out.push_back(std::move(pd));
    // Exports: class and name of the first 30 objects in the package.
    InfoSection ex{L"Exports", {}, true};
    for (size_t i = 0; i < p.exports.size() && i < 30; ++i) ex.rows.push_back({W(p.ClassOf(int32_t(i) + 1)), W(p.PathOf(int32_t(i) + 1)), true});
    if (p.exports.size() > 30) ex.rows.push_back({L"…", Format(L"%zu more", p.exports.size() - 30)});
    if (!ex.rows.empty()) out.push_back(std::move(ex));

    InfoSection r{L"References", {}};
    int assets = 0, modules = 0;
    CountRefs(p, assets, modules);
    r.rows.push_back({L"Imports", Format(L"%zu (%d assets, %d engine modules)", p.imports.size(), assets, modules)});
    if (!p.softPackageRefs.empty()) r.rows.push_back({L"Soft references", std::to_wstring(p.softPackageRefs.size())});
    out.push_back(std::move(r));
    InfoSection rl{L"References (list)", {}, true};   // the list itself is advanced
    size_t shown = 0;
    for (size_t i = 0; i < p.imports.size() && shown < 50; ++i) {
        const Import& im = p.imports[i];
        if (im.className == "Package") continue;   // the package itself is part of the object's path
        rl.rows.push_back({W(im.className), W(p.PathOf(-int32_t(i) - 1)), true});
        ++shown;
    }
    for (size_t i = 0; i < p.softPackageRefs.size() && i < 20; ++i) rl.rows.push_back({L"Soft reference", W(p.softPackageRefs[i]), true});
    if (!rl.rows.empty()) out.push_back(std::move(rl));
    return out;
}

bool EnvOn(const wchar_t* name) {
    wchar_t v[4] = {};
    return GetEnvironmentVariableW(name, v, 4) && v[0] == L'1';
}

// "T_Rock.png", "T_Rock (2).png" ... next to the file: never overwrites.
std::wstring FreeName(const std::wstring& dir, const std::wstring& base, const wchar_t* ext) {
    for (int i = 1; i < 1000; ++i) {
        std::wstring p = dir + L"\\" + base + (i == 1 ? L"" : Format(L" (%d)", i)) + ext;
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

std::wstring SafeFileName(std::wstring s) {
    for (auto& c : s) if (wcschr(L"\\/:*?\"<>|", c) || c < 32) c = L'_';
    return s.empty() ? L"asset" : s;
}

HRESULT SavePng(IWICImagingFactory* wic, IWICBitmapSource* src, const std::wstring& path) {
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    HRESULT hr = wic->CreateStream(&st);
    if (SUCCEEDED(hr)) hr = st->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fr, nullptr);
    if (SUCCEEDED(hr)) hr = fr->Initialize(nullptr);
    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = src->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = fr->SetPixelFormat(&pf);
    ComPtr<IWICFormatConverter> cv;   // straight alpha in the file
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&cv);
    if (SUCCEEDED(hr)) hr = cv->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = fr->WriteSource(cv.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (FAILED(hr)) { st.Reset(); DeleteFileW(path.c_str()); }
    return hr;
}

std::wstring NewTempDir() {
    wchar_t tmp[MAX_PATH + 1] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring d = std::wstring(tmp) + L"Pluto";
    CreateDirectoryW(d.c_str(), nullptr);
    d += L"\\preview";
    CreateDirectoryW(d.c_str(), nullptr);
    d += Format(L"\\unreal-%08X%04X", GetTickCount(), GetCurrentThreadId() & 0xFFFF);
    return CreateDirectoryW(d.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS ? d : std::wstring();
}

// ---------------------------------------------------------------- previewer
class UnrealPreviewer final : public img::ZoomView {
public:
    using ZoomView::ZoomView;
    enum : UINT { kMiExtract = kMenuSubBase, kMiPlay, kMiExtractWav, kMiCopyPkg };

    void Open(const FileInfo& f) override {
        file_ = f;
        HMONITOR mon;
        if (IsWindowVisible(host.Window())) mon = MonitorFromWindow(host.Window(), MONITOR_DEFAULTTONEAREST);
        else { POINT p; GetCursorPos(&p); mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST); }
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(mon, &mi);
        boxW_ = UINT(std::max<LONG>(mi.rcMonitor.right - mi.rcMonitor.left, 640));
        boxH_ = UINT(std::max<LONG>(mi.rcMonitor.bottom - mi.rcMonitor.top, 480));
        float s = host.Scale();
        auto L = std::make_shared<Loaded>();
        auto self = Self();
        std::wstring path = f.path;
        UINT bw = boxW_, bh = boxH_, tp = UINT(std::max(512.f, 512 * s));
        IWICImagingFactory* wic = host.WIC();
        Async([self, L, path, bw, bh, tp, wic] {
                  double t0 = NowMs();
                  Load(wic, path, bw, bh, tp, [self] { return self->Cancelled(); }, *L);
                  Log(L"unreal: %s: %s, %s, layout %d, %.1f ms%s%s", path.c_str(), W(L->pkg.MainClass()).c_str(), W(L->pkg.EngineText()).c_str(),
                      L->pkg.layoutVariant, NowMs() - t0, L->err.empty() ? L"" : L", error: ", W(L->err).c_str());
                  if (!L->shownReason.empty()) Log(L"unreal: source not shown: %s", W(L->shownReason).c_str());
              },
              [self, L] { self->Loaded_(L); });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (textureMode_) { ZoomView::Render(dc, rc); return; }
        DrawCard(dc, rc);
    }
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (textureMode_) return ZoomView::OnMouse(msg, pt, wp);
        if (!playable_) return false;
        bool was = play_.hover || play_.pressed;
        if (play_.Track(msg, pt)) { Play(); return true; }
        if (was != (play_.hover || play_.pressed)) host.Invalidate();
        return play_.Hit(pt) && msg != WM_MOUSEMOVE;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return textureMode_ ? ZoomView::CursorAt(pt) : nullptr; }
    bool OnKey(UINT vk, bool ctrl, bool shift) override { return textureMode_ ? ZoomView::OnKey(vk, ctrl, shift) : false; }
    void BuildMenu(Menu& m) override {
        if (textureMode_) ZoomView::BuildMenu(m);
        else AddMenuItems(m);
    }
    void OnMenu(UINT id) override {
        if (textureMode_) ZoomView::OnMenu(id);
        else OnSubMenu(id);
    }
    void BuildInfo(std::vector<InfoSection>& out) override { out.insert(out.end(), info_.begin(), info_.end()); }
    void OnTimer() override {
        host.StopTimer();
        RequestHiRes();
    }
    void OnDeviceLost() override {
        ZoomView::OnDeviceLost();
        thumbBmp_.Reset();
    }
    void Close() override {
        ZoomView::Close();
        host.StopTimer();
        picture_.Reset(); pictureBmp_.Reset();
        hi_.Reset(); hiBmp_.Reset();
        thumb_.Reset(); thumbBmp_.Reset();
        info_.clear();
        L_.reset();
        // A WAV written for Play that never reached the media previewer.
        if (!tempWav_.empty() && !handedOff_) {
            DeleteFileW(tempWav_.c_str());
            RemoveDirectoryW(tempWav_.substr(0, tempWav_.find_last_of(L'\\')).c_str());
        }
    }

protected:
    bool ContentHasAlpha() const override { return alpha_; }
    void DropDeviceResources() override { pictureBmp_.Reset(); hiBmp_.Reset(); }

    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        (void)m;
        if (hi_ && !hiBmp_) dc->CreateBitmapFromWicBitmap(hi_.Get(), nullptr, &hiBmp_);
        if (!hiBmp_ && picture_ && !pictureBmp_) dc->CreateBitmapFromWicBitmap(picture_.Get(), nullptr, &pictureBmp_);
        ID2D1Bitmap* b = hiBmp_ ? hiBmp_.Get() : pictureBmp_.Get();
        if (!b) return;
        D2D1_RECT_F dst = D2D1::RectF(0, 0, float(NaturalW()), float(NaturalH()));
        double k = DisplayZoom() * NaturalW() / std::max(1u, b->GetPixelSize().width);
        dc->DrawBitmap(b, &dst, 1.f, PickInterpolation(k), nullptr, nullptr);
    }

    void OnViewChanged() override {
        if (!picture_) return;
        double z = CurrentZoom(), have = DecodedScale();
        if (z > have * 1.02 && have < 0.999) host.StartTimer(150);
        else if (IsFit() && hi_) { hi_.Reset(); hiBmp_.Reset(); host.Invalidate(); }
    }

    void CopyImage() override {
        IWICBitmap* b = hi_ ? hi_.Get() : picture_.Get();
        if (!b) return;
        auto clip = std::make_shared<img::ClipData>();
        auto self = Self();
        ComPtr<IWICBitmap> keep = b;
        int rot = Rotation();
        bool alpha = alpha_;
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        Async([self, clip, keep, rot, alpha, hr] { *hr = img::BuildClipData(self->host.WIC(), keep.Get(), rot, alpha, *clip); },
              [self, clip, hr] { self->Note(SUCCEEDED(*hr) && img::PutClipData(self->host.Window(), *clip) ? L"Copied to clipboard" : L"Copy failed"); });
    }

    void AddMenuItems(Menu& m) override {
        if (!L_) return;
        m.Separator();
        bool tex = L_->hasTexture && L_->tex.reason.empty() && L_->shownReason.empty();
        if (playable_) m.Add(kMiPlay, L"Play sound");
        if (tex) m.Add(kMiExtract, L"Extract texture as PNG", nullptr, !busy_);
        else if (thumb_) m.Add(kMiExtract, L"Extract thumbnail as PNG", nullptr, !busy_);
        if (playable_) m.Add(kMiExtractWav, L"Extract sound as WAV", nullptr, !busy_);
        if (!L_->pkg.packageName.empty() && L_->pkg.packageName != "None") m.Add(kMiCopyPkg, L"Copy package path");
    }
    void OnSubMenu(UINT id) override {
        if (!L_) return;
        switch (id) {
        case kMiPlay: Play(); break;
        case kMiExtract: Extract(); break;
        case kMiExtractWav: ExtractWav(); break;
        case kMiCopyPkg: img::PutClipText(host.Window(), W(L_->pkg.packageName)); Notify(L"Package path copied"); break;
        }
    }

private:
    std::shared_ptr<UnrealPreviewer> Self() { return std::static_pointer_cast<UnrealPreviewer>(shared_from_this()); }

    void Loaded_(const std::shared_ptr<Loaded>& L) {
        if (!L->err.empty()) { host.Fail(L"Unreal package: " + W(L->err)); return; }
        L_ = L;
        info_ = BuildSections(*L, file_.size);
        const Package& p = L->pkg;
        std::wstring eng = W(p.ShortEngine());
        if (L->picture) {
            textureMode_ = true;
            picture_ = L->picture;
            L->picture.Reset();
            alpha_ = L->alpha;
            const TextureInfo& t = L->tex;
            SetNaturalSize(t.sizeX, t.sizeY);
            host.SetContentSize(t.sizeX, t.sizeY);
            SetStatusBase(Format(L"%d × %d · %s · %s%s · %s", t.sizeX, t.sizeY, TypeLabel(p).c_str(), W(FormatLabel(t.format)).c_str(),
                                 t.png ? L" (PNG)" : t.jpeg ? L" (JPEG)" : L"", eng.c_str()));
        } else {
            thumb_ = L->thumb;
            L->thumb.Reset();
            playable_ = L->hasSound && L->snd.reason.empty() && L->snd.payload.kind == Payload::kInFile;
            float s = host.Scale();
            host.SetContentSize(int(760 * s), int(680 * s));
            int assets = 0, modules = 0;
            CountRefs(p, assets, modules);
            std::wstring st = TypeLabel(p) + L" · " + eng;
            if (L->wav.channels) st += L" · " + FormatDuration(L->wav.seconds);
            st += L" · " + Plural(int(p.imports.size()), L"import", L"imports");
            st += thumb_ ? L" · Embedded thumbnail and metadata" : L" · Metadata only";
            host.SetStatus(st);
        }
        SetReady();
        host.InfoChanged();
        if (EnvOn(L"PLUTO_TEST_DUMP_INFO"))
            for (auto& s : info_) {
                Out(L"info [%s]", s.title.c_str());
                for (auto& r : s.rows) Out(L"info   %s = %s", r.key.c_str(), r.value.c_str());
            }
    }

    void Notify(const std::wstring& s) {
        if (textureMode_) { Note(s); return; }
        note_ = s;
        host.Invalidate();
        Log(L"unreal: %s", s.c_str());
    }

    double DecodedScale() const {
        IWICBitmap* b = hi_ ? hi_.Get() : picture_.Get();
        UINT w = 0, h = 0;
        if (!b || FAILED(b->GetSize(&w, &h)) || !NaturalW()) return 1.0;
        return double(w) / NaturalW();
    }

    void RequestHiRes() {
        if (hiPending_ || !picture_ || IsFit() || !L_ || DecodedScale() >= 0.999) return;
        double z = CurrentZoom();
        // 8192 px on the long side and 512 MB of pixels at most (D2D's bitmap limit and memory).
        double maxS = std::min({1.0, 8192.0 / std::max(NaturalW(), NaturalH()), std::sqrt((512.0 * 1024 * 1024) / (4.0 * NaturalW() * NaturalH()))});
        double s = std::min(maxS, z >= 0.5 ? 1.0 : z * 2.0);
        if (s <= DecodedScale() * 1.01) return;
        UINT tw = UINT(std::max(1L, std::lround(NaturalW() * s))), th = UINT(std::max(1L, std::lround(NaturalH() * s)));
        hiPending_ = true;
        auto self = Self();
        auto res = std::make_shared<ComPtr<IWICBitmap>>();
        auto L = L_;
        std::wstring path = file_.path;
        Async([self, res, L, path, tw, th] {
                  auto src = OpenFileSource(path);
                  bool a = false;
                  std::string why;
                  if (src) *res = DecodeTexture(self->host.WIC(), *src, L->tex, tw, th, [self] { return self->Cancelled(); }, a, why);
                  Log(L"unreal: hi-res %ux%u %s", tw, th, *res ? L"ok" : W(why).c_str());
              },
              [self, res] {
                  self->hiPending_ = false;
                  if (*res && !self->IsFit()) { self->hi_ = *res; self->hiBmp_.Reset(); self->pictureBmp_.Reset(); self->host.Invalidate(); }
                  self->OnViewChanged();
              });
    }

    // ---- card
    void DrawCard(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
        if (!L_) return;
        const Theme& th = host.GetTheme();
        ui::Painter p(dc, th, host.DWrite());
        const Package& pk = L_->pkg;
        float W_ = rc.right - rc.left, H = rc.bottom - rc.top;
        float colW = std::min(W_ - 2 * Tok::S5, 640.f), x0 = rc.left + (W_ - colW) / 2;

        // rows of the card
        std::vector<std::pair<std::wstring, std::wstring>> rows;
        if (!pk.packageName.empty() && pk.packageName != "None") rows.push_back({L"Package", W(pk.packageName)});
        int assets = 0, modules = 0;
        CountRefs(pk, assets, modules);
        rows.push_back({L"References", Plural(assets, L"asset", L"assets") + L", " + Plural(modules, L"engine module", L"engine modules") +
                                           (pk.softPackageRefs.empty() ? L"" : L", " + Plural(int(pk.softPackageRefs.size()), L"soft reference", L"soft references"))});
        if (L_->hasTexture)
            rows.push_back({L"Source", Format(L"%d × %d · %s", L_->tex.sizeX, L_->tex.sizeY, W(FormatLabel(L_->tex.format)).c_str()) +
                                           (L_->tex.png ? L" · PNG" : L_->tex.jpeg ? L" · JPEG" : L"")});
        if (L_->wav.channels)
            rows.push_back({L"Sound", FormatDuration(L_->wav.seconds) + Format(L" · %d Hz · %s", L_->wav.rate,
                                                                                 L_->wav.channels == 1 ? L"mono" : L_->wav.channels == 2 ? L"stereo" : Format(L"%d channels", L_->wav.channels).c_str())});
        if (!pk.savedBy.Empty()) rows.push_back({L"Saved by", W(pk.savedBy.Text())});
        std::wstring reason = !L_->shownReason.empty() ? W(L_->shownReason) : W(L_->snd.reason);

        constexpr float kRowH = 28, kHead = 64;
        float cardH = Tok::S4 + kHead + Tok::S2 + rows.size() * kRowH + (reason.empty() ? 0 : kRowH) + (playable_ ? Tok::S3 + Tok::Ctl : 0) +
                      (note_.empty() ? 0 : kRowH) + Tok::S4;
        float visualMaxH = std::max(96.f, H - cardH - 3 * Tok::S5);
        // visual: the thumbnail (at most 2x its pixels) or the type tile
        float vy = rc.top + Tok::S5, vh;
        if (thumb_ && !thumbBmp_) dc->CreateBitmapFromWicBitmap(thumb_.Get(), nullptr, &thumbBmp_);
        if (thumbBmp_) {
            D2D1_SIZE_U px = thumbBmp_->GetPixelSize();
            float s = host.Scale();
            float k = std::min({colW / px.width, visualMaxH / px.height, 2.f / s});
            float w = px.width * k, h = px.height * k;
            float tx = rc.left + (W_ - w) / 2;
            D2D1_RECT_F r = D2D1::RectF(std::round(tx), std::round(vy), std::round(tx) + w, std::round(vy) + h);
            p.FillRound(r, Tok::Radius, th.canvas);
            dc->DrawBitmap(thumbBmp_.Get(), r, 1.f, k * s > 1.01f ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            p.StrokeRound(r, Tok::Radius, th.border);
            vh = h;
        } else {
            float t = std::min(160.f, visualMaxH);
            D2D1_RECT_F r = D2D1::RectF(rc.left + (W_ - t) / 2, vy, rc.left + (W_ + t) / 2, vy + t);
            p.FillRound(r, Tok::Radius, th.selection);
            p.Glyph(GlyphFor(pk.MainClass()), r, std::min(56.f, t * 0.4f), th.accent);
            vh = t;
        }
        // card
        float cy = vy + vh + Tok::S5;
        D2D1_RECT_F card = D2D1::RectF(x0, cy, x0 + colW, cy + cardH);
        p.Card(card);
        float ix = x0 + Tok::S4, ir = x0 + colW - Tok::S4, y = cy + Tok::S4;
        float tx = ix;
        if (thumbBmp_) {   // with a thumbnail above, a small type tile says what it is; without, the big tile above does
            D2D1_RECT_F tile = D2D1::RectF(ix, y + 8, ix + 48, y + 56);
            p.FillRound(tile, Tok::Radius, th.selection);
            p.Glyph(GlyphFor(pk.MainClass()), tile, Tok::IconLg, th.accent);
            tx = ix + 48 + Tok::S3;
        }
        p.Text(W(pk.AssetName()), D2D1::RectF(tx, y + 6, ir, y + 34), Tok::Subtitle, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(TypeLabel(pk) + L" · " + W(pk.EngineText()) + L" · " + FormatSize(file_.size), D2D1::RectF(tx, y + 34, ir, y + 56), Tok::Body, th.textDim);
        y += kHead;
        p.Divider(ix, ir, y + Tok::S1);
        y += Tok::S2;
        float kw = 110;
        for (auto& r : rows) {
            p.Text(r.first, D2D1::RectF(ix, y, ix + kw, y + kRowH), Tok::Body, th.textDim);
            p.Text(r.second, D2D1::RectF(ix + kw + Tok::S3, y, ir, y + kRowH), Tok::Body, th.text);
            y += kRowH;
        }
        if (!reason.empty()) {
            std::wstring lead = L_->hasSound || IsSoundClass(pk.MainClass()) ? L"Can't play: " : thumbBmp_ ? L"Showing the thumbnail: " : L"Can't show: ";
            p.Text(lead + reason, D2D1::RectF(ix, y, ir, y + kRowH), Tok::Body, th.caution);
            y += kRowH;
        }
        if (!note_.empty()) {
            p.Text(note_, D2D1::RectF(ix, y, ir, y + kRowH), Tok::Body, th.success);
            y += kRowH;
        }
        if (playable_) {
            y += Tok::S3;
            float bw = p.TextButtonWidth(L"Play", ui::Icon::Play);
            play_.rect = D2D1::RectF(ix, y, ix + bw, y + Tok::Ctl);
            p.TextButton(play_, L"Play", ui::BtnKind::Primary, ui::Icon::Play);
        }
    }

    // ---- actions
    void Play() {
        if (!playable_ || busy_ || !L_) return;
        busy_ = true;
        auto self = Self();
        auto L = L_;
        auto out = std::make_shared<std::wstring>();
        auto err = std::make_shared<std::string>();
        std::wstring path = file_.path, name = SafeFileName(W(L->pkg.AssetName()));
        Async([self, L, out, err, path, name] {
                  auto src = OpenFileSource(path);
                  std::vector<uint8_t> d;
                  if (!src || !LoadPayload(*src, L->snd.payload, 2048u << 20, d, *err, [self] { return self->Cancelled(); }) ||
                      !SoundToWav(L->snd, d, *err))
                      return;
                  const wchar_t* ext = d.size() > 4 && memcmp(d.data(), "OggS", 4) == 0 ? L".ogg" : d.size() > 4 && memcmp(d.data(), "fLaC", 4) == 0 ? L".flac" : L".wav";
                  std::wstring dir = NewTempDir();
                  if (dir.empty()) { *err = "can't create a temp folder"; return; }
                  std::wstring f = dir + L"\\" + name + ext;
                  HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
                  DWORD wr = 0;
                  bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, d.data(), DWORD(d.size()), &wr, nullptr) && wr == d.size();
                  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                  if (!ok) { DeleteFileW(f.c_str()); *err = "can't write the temp file"; return; }
                  *out = f;
              },
              [self, out, err] {
                  self->busy_ = false;
                  if (out->empty()) { self->Notify(L"Can't play: " + W(*err)); return; }
                  self->tempWav_ = *out;
                  self->handedOff_ = true;   // the media previewer has it now; the host clears the folder when the window hides
                  Log(L"unreal: playing %s", out->c_str());
                  self->host.PreviewPath(*out);
              });
    }

    void Extract() {
        if (busy_ || !L_) return;
        busy_ = true;
        auto self = Self();
        auto L = L_;
        auto saved = std::make_shared<std::wstring>();
        auto err = std::make_shared<std::string>();
        std::wstring path = file_.path;
        IWICImagingFactory* wic = host.WIC();
        Async([self, L, saved, err, path, wic] {
                  auto src = OpenFileSource(path);
                  if (!src) { *err = "can't open the file"; return; }
                  ComPtr<IWICBitmap> bmp;
                  bool tex = L->hasTexture && L->tex.reason.empty() && L->shownReason.empty();
                  if (tex) {
                      bool a = false;
                      bmp = DecodeTexture(wic, *src, L->tex, 16384, 16384, [self] { return self->Cancelled(); }, a, *err, uint64_t(1) << 30);
                  } else {
                      std::vector<uint8_t> bytes;
                      int w, h;
                      if (ReadThumbnail(*src, L->pkg, bytes, w, h)) bmp = DecodeEncoded(wic, bytes, 16384, 16384);
                      if (!bmp) *err = "no thumbnail in the file";
                  }
                  if (!bmp) return;
                  std::wstring dir = path.substr(0, path.find_last_of(L"\\/"));
                  std::wstring out = FreeName(dir, SafeFileName(W(L->pkg.AssetName())), L".png");
                  if (out.empty()) { *err = "no free file name"; return; }
                  HRESULT hr = SavePng(wic, bmp.Get(), out);
                  if (FAILED(hr)) { *err = "can't write the PNG"; return; }
                  *saved = out;
              },
              [self, saved, err] {
                  self->busy_ = false;
                  if (saved->empty()) { self->Notify(L"Extract failed: " + W(*err)); return; }
                  Log(L"unreal: saved %s", saved->c_str());
                  self->Notify(L"Saved " + saved->substr(saved->find_last_of(L'\\') + 1));
              });
    }

    void ExtractWav() {
        if (busy_ || !L_ || !playable_) return;
        busy_ = true;
        auto self = Self();
        auto L = L_;
        auto saved = std::make_shared<std::wstring>();
        auto err = std::make_shared<std::string>();
        std::wstring path = file_.path;
        Async([self, L, saved, err, path] {
                  auto src = OpenFileSource(path);
                  std::vector<uint8_t> d;
                  if (!src || !LoadPayload(*src, L->snd.payload, 2048u << 20, d, *err) || !SoundToWav(L->snd, d, *err)) return;
                  std::wstring dir = path.substr(0, path.find_last_of(L"\\/"));
                  std::wstring out = FreeName(dir, SafeFileName(W(L->pkg.AssetName())), L".wav");
                  HANDLE h = out.empty() ? INVALID_HANDLE_VALUE : CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
                  DWORD wr = 0;
                  bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, d.data(), DWORD(d.size()), &wr, nullptr) && wr == d.size();
                  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                  if (!ok) { if (!out.empty()) DeleteFileW(out.c_str()); *err = "can't write the WAV"; return; }
                  *saved = out;
              },
              [self, saved, err] {
                  self->busy_ = false;
                  self->Notify(saved->empty() ? L"Extract failed: " + W(*err) : L"Saved " + saved->substr(saved->find_last_of(L'\\') + 1));
              });
    }

    FileInfo file_;
    UINT boxW_ = 1920, boxH_ = 1080;
    std::shared_ptr<Loaded> L_;
    std::vector<InfoSection> info_;
    bool textureMode_ = false, alpha_ = false, playable_ = false, busy_ = false, hiPending_ = false, handedOff_ = false;
    ComPtr<IWICBitmap> picture_, hi_, thumb_;
    ComPtr<ID2D1Bitmap> pictureBmp_, hiBmp_, thumbBmp_;
    ui::Button play_;
    std::wstring note_, tempWav_;
};

} // namespace

// ---------------------------------------------------------------- Explorer thumbnails / grid
namespace unr {
bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    auto src = OpenFileSource(path);
    Package pkg;
    std::string err;
    if (!src || !ReadPackage(*src, pkg, err, cancelled)) return false;
    ComPtr<IWICBitmap> bmp;
    int main = pkg.MainExport();
    if (main >= 0 && IsTextureClass(pkg.MainClass())) {
        TextureInfo t;
        if (ReadTextureInfo(*src, pkg, main, t, err) && t.reason.empty()) {
            bool a = false;
            bmp = DecodeTexture(wic, *src, t, UINT(px), UINT(px), cancelled, a, err);
        }
    }
    if (!bmp) {
        std::vector<uint8_t> bytes;
        int w, h;
        if (ReadThumbnail(*src, pkg, bytes, w, h)) bmp = DecodeEncoded(wic, bytes, UINT(px), UINT(px));
    }
    return bmp && thumbs::FromBitmap(bmp.Get(), px, wic, out);
}
} // namespace unr

void RegisterUnrealPreviewers() {
    PreviewerDesc d{L"unreal.asset", kPrioDocument, [](const FileInfo& f) { return !f.isDir && (f.ext == L"uasset" || f.ext == L"umap"); },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<UnrealPreviewer>(h); }};
    d.category = L"Projects";
    d.exts = L"uasset umap";
    d.about = L"Unreal Engine assets and levels saved by the editor (UE 5.0 to the latest, and UE4), read without Unreal: "
              L"textures show their imported source picture (PNG-compressed or raw 8 / 16-bit and float formats) with zoom like "
              L"any image; other assets show the thumbnail the editor saved in the file, or a type tile, with the asset's name, "
              L"class, engine version and references. Sound waves play their imported WAV. The info panel lists the package "
              L"(versions, saved-by engine, flags, GUID), asset registry tags and the first 50 references. Sources compressed "
              L"with Oodle or virtualized outside the file fall back to the thumbnail, with the reason. Right-click to extract "
              L"the texture or thumbnail as a PNG next to the file. Cooked game files (.pak, .ucas) are not read.";
    AddPreviewer(d);
}

} // namespace glimpse
