// macOS "AppleDouble" sidecar files: "._photo.jpg" (or "_photo.jpg" after some copy tools / unzippers strip the
// dot). A Mac writes one beside every file it copies to a disk that can't hold Mac metadata (FAT / exFAT / NTFS
// shares, zip files). It is a few hundred bytes of Finder info and extended attributes - no picture or sound - so it
// carries the real file's extension and players fail on it. We recognise it by its magic number, say what it is,
// list the attributes it holds and offer to preview the real file beside it.
#include "fil_common.h"
#include "core/menu.h"
#include "ui/ui.h"
#include <cwctype>

namespace glimpse {
namespace {

constexpr uint32_t kAppleDouble = 0x00051607, kAppleSingle = 0x00051600;

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
std::wstring Upper(std::wstring s) { for (auto& c : s) c = (wchar_t)towupper(c); return s; }

// The file it belongs to: "._x" / "_x" -> "x" in the same folder.
std::wstring RealFileOf(const FileInfo& f) {
    size_t cut = f.name.rfind(L"._", 0) == 0 ? 2 : f.name.rfind(L"_", 0) == 0 ? 1 : 0;
    if (!cut || f.name.size() <= cut) return L"";
    size_t slash = f.path.find_last_of(L"\\/");
    return f.path.substr(0, slash + 1) + f.name.substr(cut);
}

std::wstring Friendly(const std::string& attr) {
    if (attr == "com.apple.quarantine") return L"downloaded from the internet (quarantine flag)";
    if (attr.rfind("com.apple.metadata:kMDItemWhereFroms", 0) == 0) return L"where it was downloaded from";
    if (attr.rfind("com.apple.lastuseddate", 0) == 0) return L"when it was last opened";
    if (attr == "com.apple.FinderInfo") return L"Finder flags and label";
    if (attr.rfind("com.apple.metadata:_kMDItemUserTags", 0) == 0) return L"Finder tags";
    if (attr == "com.apple.ResourceFork") return L"resource fork";
    if (attr.rfind("com.apple.macl", 0) == 0) return L"app access list";
    if (attr.rfind("com.apple.provenance", 0) == 0) return L"which app created it";
    return L"";
}

struct Parsed {
    bool ok = false;
    bool single = false;
    bool finderInfo = false, resourceFork = false;
    uint32_t resourceBytes = 0;
    std::vector<std::string> attrs;
};

// Header: magic, version, 16 filler bytes, entry count, then {id, offset, length} per entry. Entry 9 (Finder info) of
// a Mac OS X AppleDouble file is extended: 32 bytes of Finder info, 2 padding bytes, then an "ATTR" block with the
// extended attributes (header of 36 bytes, entries {offset, length, flags, name length, name} aligned to 4).
Parsed Parse(const std::vector<uint8_t>& b) {
    Parsed r;
    if (b.size() < 26) return r;
    uint32_t magic = Be32(b.data());
    if (magic != kAppleDouble && magic != kAppleSingle) return r;
    r.single = magic == kAppleSingle;
    uint16_t n = Be16(&b[24]);
    if (26 + size_t(n) * 12 > b.size()) return r;
    r.ok = true;
    for (uint16_t i = 0; i < n; ++i) {
        const uint8_t* e = &b[26 + size_t(i) * 12];
        uint32_t id = Be32(e), off = Be32(e + 4), len = Be32(e + 8);
        if (id == 2) { r.resourceFork = len > 0; r.resourceBytes = len; }
        if (id != 9) continue;
        r.finderInfo = true;
        size_t a = size_t(off) + 34;
        if (len < 34 + 36 || a + 36 > b.size() || memcmp(&b[a], "ATTR", 4) != 0) continue;
        uint16_t count = Be16(&b[a + 34]);
        size_t p = a + 36;
        for (uint16_t k = 0; k < count && k < 64; ++k) {
            if (p + 11 > b.size()) break;
            uint8_t nameLen = b[p + 10];
            if (p + 11 + nameLen > b.size()) break;
            std::string name(reinterpret_cast<const char*>(&b[p + 11]), nameLen);
            while (!name.empty() && name.back() == '\0') name.pop_back();
            if (!name.empty()) r.attrs.push_back(name);
            p = (p + 11 + nameLen + 3) & ~size_t(3);
        }
    }
    return r;
}

class AppleDoublePreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        file_ = f;
        real_ = RealFileOf(f);
        realExists_ = !real_.empty() && GetFileAttributesW(real_.c_str()) != INVALID_FILE_ATTRIBUTES;
        auto res = std::make_shared<Parsed>();
        std::wstring path = f.path;
        Async(
            [res, path] {
                HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (h == INVALID_HANDLE_VALUE) return;
                std::vector<uint8_t> b(64 * 1024);
                DWORD got = 0;
                ReadFile(h, b.data(), DWORD(b.size()), &got, nullptr);
                CloseHandle(h);
                b.resize(got);
                *res = Parse(b);
            },
            [this, res] {
                if (!res->ok) { host.Fail(L"not an AppleDouble / AppleSingle file"); return; }
                info_ = *res;
                float s = host.Scale();
                host.SetContentSize(int(620 * s), int(440 * s));
                host.SetStatus(info_.single ? L"macOS AppleSingle file" : L"macOS metadata (AppleDouble)");
                SetReady();
            });
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        const Theme& th = host.GetTheme();
        if (!fmtTitle_) {
            fmtTitle_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Subtitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            fmtBody_ = fil::MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
            if (fmtBody_) fmtBody_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, 1.3f, 1.f);
        }
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        if (!fmtTitle_ || !fmtBody_ || !br_) return;

        std::wstring realName = real_.substr(real_.find_last_of(L"\\/") + 1);
        // "an MP4 file", "a JPG file": the article follows how the first letter is spoken.
        std::wstring ext = Upper(file_.ext);
        bool an = !ext.empty() && wcschr(L"AEFHILMNORSX", ext[0]);
        std::wstring title = L"Mac metadata, not " + (ext.empty() ? std::wstring(L"a real file") : (an ? L"an " : L"a ") + ext + L" file");
        std::wstring body = L"A Mac made this small file (" + FormatSize(file_.size) + L") when it copied “" + realName +
                            L"” to a drive or zip that can't store Mac information. It holds no picture or sound, so it "
                            L"can't be played or opened. You can delete it safely.";
        body += realExists_ ? L"\n\nThe real file is right beside it." : L"\n\nThe real file isn't in this folder.";
        std::wstring held;
        if (info_.finderInfo) held += L"\n• Finder information";
        if (info_.resourceFork) held += L"\n• resource fork (" + FormatSize(info_.resourceBytes) + L")";
        for (auto& a : info_.attrs) {
            std::wstring w(a.begin(), a.end()), f = Friendly(a);
            held += L"\n• " + (f.empty() ? w : f + L"  (" + w + L")");
        }
        if (!held.empty()) body += L"\n\nIt holds:" + held;

        float W = rc.right - rc.left, cx = rc.left + W / 2, wrap = std::max(1.f, std::min(W - 48, 560.f));
        ComPtr<IDWriteTextLayout> tl, bl;
        host.DWrite()->CreateTextLayout(title.c_str(), UINT32(title.size()), fmtTitle_.Get(), wrap, 80.f, &tl);
        host.DWrite()->CreateTextLayout(body.c_str(), UINT32(body.size()), fmtBody_.Get(), wrap, 600.f, &bl);
        DWRITE_TEXT_METRICS tm{}, bm{};
        if (tl) tl->GetMetrics(&tm);
        if (bl) bl->GetMetrics(&bm);
        const float glyphH = 56;
        float blockH = glyphH + ui::Tok::S4 + tm.height + ui::Tok::S2 + bm.height + ui::Tok::S5 + ui::Tok::Btn;
        float y = rc.top + std::max(ui::Tok::S5, (rc.bottom - rc.top - blockH) / 2);
        ui::Painter p(dc, th, host.DWrite());
        p.Glyph(ui::Icon::Info, D2D1::RectF(cx - glyphH / 2, y, cx + glyphH / 2, y + glyphH), 40.f, th.textDim);
        y += glyphH + ui::Tok::S4;
        float x = cx - wrap / 2;
        br_->SetColor(th.text);
        if (tl) dc->DrawTextLayout(D2D1::Point2F(x, y), tl.Get(), br_.Get());
        y += tm.height + ui::Tok::S2;
        br_->SetColor(th.textDim);
        if (bl) dc->DrawTextLayout(D2D1::Point2F(x, y), bl.Get(), br_.Get());
        y += bm.height + ui::Tok::S5;

        // [Preview <real file>] (accent) [Show in folder]; only Show in folder when the real file is missing.
        std::wstring previewLabel = L"Preview the real file";
        const wchar_t* withReal[2] = {previewLabel.c_str(), L"Show in folder"};
        const wchar_t* withoutReal[1] = {L"Show in folder"};
        int n = realExists_ ? 2 : 1;
        if (fil::DrawButtonRow(dc, th, host, btn_, realExists_ ? withReal : withoutReal, n, cx, y)) host.Invalidate();
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM) override {
        bool handled = false;
        int n = realExists_ ? 2 : 1;
        for (int i = 0; i < n; ++i) {
            bool wasHover = btn_[i].hover, wasPressed = btn_[i].pressed;
            if (btn_[i].Track(msg, pt)) { Act(realExists_ ? i : 1); handled = true; }
            if (btn_[i].hover != wasHover || btn_[i].pressed != wasPressed) host.Invalidate();
            if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && btn_[i].pressed) handled = true;
        }
        return handled;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        for (auto& b : btn_) if (b.Hit(pt)) return LoadCursorW(nullptr, IDC_HAND);
        return nullptr;
    }
    void BuildMenu(Menu& m) override {
        if (realExists_) m.Add(1, L"Preview the real file");
    }
    void OnMenu(UINT id) override { if (id == 1) Act(0); }
    void BuildInfo(std::vector<InfoSection>& out) override {
        InfoSection s;
        s.title = L"Mac metadata";
        s.rows.push_back({L"Kind", info_.single ? L"AppleSingle" : L"AppleDouble (Mac OS X)"});
        s.rows.push_back({L"Belongs to", real_.empty() ? L"-" : real_.substr(real_.find_last_of(L"\\/") + 1)});
        s.rows.push_back({L"Real file", realExists_ ? L"in this folder" : L"not found"});
        for (auto& a : info_.attrs) s.rows.push_back({L"Attribute", std::wstring(a.begin(), a.end())});
        out.push_back(std::move(s));
    }
    void OnDeviceLost() override { br_.Reset(); }

private:
    void Act(int i) {
        if (i == 1) { fil::RevealInExplorer(file_.path); return; }
        // PreviewPath replaces this previewer: never from inside our own OnMouse call.
        auto self = std::static_pointer_cast<AppleDoublePreviewer>(shared_from_this());
        std::wstring real = real_;
        host.Post([self, real] { if (!self->Cancelled()) self->host.PreviewPath(real); });
    }

    FileInfo file_;
    std::wstring real_;
    bool realExists_ = false;
    Parsed info_;
    ComPtr<ID2D1SolidColorBrush> br_;
    ComPtr<IDWriteTextFormat> fmtTitle_, fmtBody_;
    ui::Button btn_[2];
};

} // namespace

void RegisterAppleDoublePreviewer() {
    // Above every content previewer (the sidecar has the real file's extension, e.g. .MP4), but only for small files
    // whose name follows the convention; Open checks the magic number and falls through when it isn't one.
    PreviewerDesc d{L"files.appledouble", kPrioSpecific + 5,
                    [](const FileInfo& f) {
                        if (f.isDir || f.size == 0 || f.size > 4u * 1024 * 1024) return false;
                        if (f.name.rfind(L"._", 0) == 0) return true;
                        if (f.name.rfind(L"_", 0) != 0) return false;
                        std::wstring real = RealFileOf(f);   // "_x": only when "x" sits beside it (cheap, same folder)
                        return !real.empty() && GetFileAttributesW(real.c_str()) != INVALID_FILE_ATTRIBUTES;
                    },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<AppleDoublePreviewer>(h); }};
    d.category = nullptr;   // a helper for every type, never switched off
    d.exts = nullptr;
    d.about = L"macOS metadata files (“._name”, also “_name”): what they are, the Mac information they "
              L"hold, and a button to preview the real file beside them.";
    AddPreviewer(d);
}

} // namespace glimpse
