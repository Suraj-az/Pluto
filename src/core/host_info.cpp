// Pluto - the info panel (key I / action "info.toggle"): a right-side child window of the preview window with
// MediaInfo-style sections. The host adds a "File" section first; the previewer adds its own (Previewer::BuildInfo).
// Rows wrap long values, mono rows use the mono font, link rows open a URL / show a path in Explorer. Click a row to
// pick it (Ctrl+C copies it); right-click copies the value, the row or everything as text.
#include "host.h"
#include "config.h"
#include "keymap.h"
#include "menu.h"
#include "ui/ui_tree.h"
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>

namespace glimpse {

namespace {
constexpr float kPad = ui::Tok::S4;      // panel padding
constexpr float kKeyW = 104;             // key column
constexpr float kRowMinH = 22;
constexpr float kScrollStep = 48;

std::wstring Thousands(uint64_t v) {
    std::wstring s = std::to_wstring(v), out;
    int n = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (n && n % 3 == 0) out.insert(out.begin(), L',');
        out.insert(out.begin(), *it);
        ++n;
    }
    return out;
}

bool IsUrl(const std::wstring& s) {
    return s.rfind(L"http://", 0) == 0 || s.rfind(L"https://", 0) == 0 || s.rfind(L"mailto:", 0) == 0 || s.rfind(L"geo:", 0) == 0;
}
} // namespace

LRESULT CALLBACK PreviewHost::InfoProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
    auto* self = reinterpret_cast<PreviewHost*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self) return DefWindowProcW(h, m, w, l);
    if (!self->info_) self->info_ = h;
    return self->OnInfo(m, w, l);
}

void PreviewHost::InvalidateInfo() {
    // Any thread; coalesced on the UI thread by TIMER_INFO.
    if (hwnd_) PostMessageW(hwnd_, WM_APP + 102, 0, 0);
}

void PreviewHost::CopyText(const std::wstring& text) {
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return;
    memcpy(GlobalLock(g), text.c_str(), bytes);
    GlobalUnlock(g);
    if (OpenClipboard(hwnd_)) { EmptyClipboard(); SetClipboardData(CF_UNICODETEXT, g); CloseClipboard(); }
    else GlobalFree(g);
    if (scriptOut) scriptOut(L"clipboard: " + text);
}

void PreviewHost::ToggleInfo() {
    infoOpen_ = !infoOpen_;
    if (!testMode_) CfgSetInt(L"info_panel", infoOpen_ ? 1 : 0);   // remembered (tests never write settings)
    infoSel_ = infoHover_ = -1;
    if (infoOpen_ && fileTypeName_.empty() && !file_.path.empty()) {
        UINT gen = ++infoGen_;
        std::wstring p = file_.path;
        sta_.Push([this, gen, p] {
            if (gen != infoGen_) return;
            std::wstring t = ShellTypeName(p);
            Post([this, gen, t] { if (gen == infoGen_) { fileTypeName_ = t; RebuildInfo(); } });
        });
    }
    if (!infoOpen_) { infoSurf_ = {}; info_s_.clear(); }
    else { infoIn_.Jump(0.f); infoIn_.Set(1.f, ui::Tok::DurMax); }   // slide in (jumps when animations are off)
    // Grow / shrink the window by the panel so the content keeps its size (unless the user sized it or it's full screen).
    if (visible_ && !fullscreen_ && !IsZoomed(hwnd_)) {
        RECT r;
        GetWindowRect(hwnd_, &r);
        int d = int(320 * scale_ + .5f) * (infoOpen_ ? 1 : -1);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        r.right += d;
        if (r.right > mi.rcWork.right) { OffsetRect(&r, mi.rcWork.right - r.right, 0); if (r.left < mi.rcWork.left) r.left = mi.rcWork.left; }
        SetWindowPos(hwnd_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    Layout();
    RebuildInfo();
    if (scriptOut) scriptOut(infoOpen_ ? L"info panel: open" : L"info panel: closed");
}

void PreviewHost::RebuildInfo() {
    KillTimer(hwnd_, 9 /*TIMER_INFO*/);
    if (!infoOpen_) return;
    info_s_.clear();
    if (!file_.path.empty()) {
        InfoSection f;
        f.title = L"File";
        f.rows.push_back({L"Name", file_.name});
        if (curName_ == L"files.info" || curName_ == L"core.info") f.rows.push_back({L"Preview", status_});
        std::wstring type = fileTypeName_;
        if (type.empty()) type = file_.isDir ? L"Folder" : file_.ext.empty() ? L"File" : ToLower(file_.ext) + L" file";
        f.rows.push_back({L"Type", type});
        if (!file_.isDir) f.rows.push_back({L"Size", FormatSize(file_.size) + (file_.size >= 1024 ? L"  (" + Thousands(file_.size) + L" bytes)" : L"")});
        if (file_.created.dwLowDateTime || file_.created.dwHighDateTime) f.rows.push_back({L"Created", FormatFileTime(file_.created)});
        if (file_.modified.dwLowDateTime || file_.modified.dwHighDateTime) f.rows.push_back({L"Modified", FormatFileTime(file_.modified)});
        std::wstring attrs;
        if (file_.attrs & FILE_ATTRIBUTE_READONLY) attrs += L"Read-only  ";
        if (file_.attrs & FILE_ATTRIBUTE_HIDDEN) attrs += L"Hidden  ";
        if (file_.attrs & FILE_ATTRIBUTE_SYSTEM) attrs += L"System  ";
        if (file_.attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) attrs += L"Online-only  ";
        if (file_.attrs & FILE_ATTRIBUTE_COMPRESSED) attrs += L"Compressed  ";
        if (file_.attrs & FILE_ATTRIBUTE_ENCRYPTED) attrs += L"Encrypted  ";
        while (!attrs.empty() && attrs.back() == L' ') attrs.pop_back();
        if (!attrs.empty()) f.rows.push_back({L"Attributes", attrs});
        InfoRow path{L"Path", file_.path, true, file_.path};
        f.rows.push_back(path);
        info_s_.push_back(std::move(f));
    }
    if (cur_) {
        try { cur_->BuildInfo(info_s_); } catch (...) { Log(L"BuildInfo threw (%s)", curName_.c_str()); }
    }
    // Drop empty sections / rows without a value.
    for (auto& s : info_s_)
        s.rows.erase(std::remove_if(s.rows.begin(), s.rows.end(), [](const InfoRow& r) { return r.value.empty() && r.key.empty(); }), s.rows.end());
    info_s_.erase(std::remove_if(info_s_.begin(), info_s_.end(), [](const InfoSection& s) { return s.rows.empty(); }), info_s_.end());
    // advanced sections go to the end (under the "Advanced" header), each group in the previewer's order.
    std::stable_partition(info_s_.begin(), info_s_.end(), [](const InfoSection& s) { return !s.advanced; });
    if (infoSel_ >= 0 && infoSel_ >= (int)infoHits_.size()) infoSel_ = -1;
    if (info_) {
        std::wstring description = L"File information";
        for (const auto& section : info_s_) {
            if (section.advanced && !infoAdv_) continue;
            for (const auto& row : section.rows) {
                if (description.size() >= 4096) break;
                description += L"\n" + row.key + L": " + row.value.substr(0, 512);
            }
        }
        SetWindowTextW(info_, description.c_str());
    }
    if (info_) InvalidateRect(info_, nullptr, FALSE);
}

void PreviewHost::PaintInfo() {
    if (!EnsureSurface(info_, infoSurf_)) return;
    auto* dc = infoSurf_.dc.Get();
    RECT rc;
    GetClientRect(info_, &rc);
    float W = rc.right / scale_, H = rc.bottom / scale_;
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(theme_.bg);
    ui::Painter p(dc, theme_, dw_.Get());
    // Opening: the content slides 24 DIP in from the right and fades in; a layer only while it moves.
    float in = infoIn_.Running() ? infoIn_.Value() : 1.f;   // Anim is eased already
    ComPtr<ID2D1Layer> fade;
    if (in < 1.f) {
        dc->SetTransform(D2D1::Matrix3x2F::Translation((1.f - in) * 24.f, 0));
        if (SUCCEEDED(dc->CreateLayer(nullptr, &fade)))
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), in), fade.Get());
        ui::SetFrameTimer(hwnd_, 10 /*TIMER_OVERLAY_FRAME*/);   // the slide-in at the display's rate (host.cpp OverlayTick)
    }
    infoHits_.clear();
    float valX = kPad + kKeyW + ui::Tok::S2, valW = std::max(40.f, W - valX - kPad);
    float y = ui::Tok::S3 - infoScroll_;
    auto layout = [&](const std::wstring& s, IDWriteTextFormat* f, float w) {
        ComPtr<IDWriteTextLayout> tl;
        if (f) dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, w, 100000.f, &tl);
        return tl;
    };
    bool advHeader = false;   // the "Advanced" header has been drawn (the sections after it are the advanced ones)
    for (int si = 0; si < (int)info_s_.size(); ++si) {
        const InfoSection& sec = info_s_[si];
        if (sec.advanced && !advHeader) {
            // One collapsible header for every advanced section: "Advanced" + a chevron at the right (like a Fluent
            // expander). Collapsed by default; the click target is the whole row.
            advHeader = true;
            if (si > 0) {
                y += ui::Tok::S2;
                dc->FillRectangle(D2D1::RectF(kPad, y, W - kPad, y + 1.f / scale_), p.Brush(theme_.border));
                y += ui::Tok::S2;
            }
            D2D1_RECT_F hr = D2D1::RectF(kPad - 6, y, W - kPad + 6, y + 32);
            int hit = (int)infoHits_.size();
            infoHits_.push_back({hr, -1, -1});
            if (hit == infoHover_) p.FillRound(hr, ui::Tok::RadiusSm, theme_.subtleHover);
            int n = (int)info_s_.size() - si;
            p.Text(L"Advanced", D2D1::RectF(kPad, y, W - kPad - 28, y + 32), ui::Tok::Text, theme_.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            float tw = p.MeasureText(L"Advanced", ui::Tok::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            if (!infoAdv_)   // collapsed: say what is inside
                p.Text(Format(L"%d %s", n, n == 1 ? L"section" : L"sections"), D2D1::RectF(kPad + tw + ui::Tok::S2, y, W - kPad - 28, y + 32),
                       ui::Tok::Caption, theme_.textDim);
            p.Glyph(infoAdv_ ? ui::Icon::ChevronDown : ui::Icon::Right, D2D1::RectF(W - kPad - 24, y, W - kPad, y + 32), 12.f, theme_.textDim);
            y += 32;
            if (!infoAdv_) break;
            y += ui::Tok::S1;
        } else if (si > 0) {
            y += ui::Tok::S2;
            dc->FillRectangle(D2D1::RectF(kPad, y, W - kPad, y + 1.f / scale_), p.Brush(theme_.border));
            y += ui::Tok::S3;
        }
        p.Text(sec.title, D2D1::RectF(kPad, y, W - kPad, y + 24), ui::Tok::Text, theme_.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        y += 28;
        for (int ri = 0; ri < (int)sec.rows.size(); ++ri) {
            const InfoRow& row = sec.rows[ri];
            auto kl = layout(row.key, fmtInfoKey_.Get(), kKeyW);
            auto vl = layout(row.value, row.mono ? fmtInfoMono_.Get() : fmtInfoVal_.Get(), valW);
            DWRITE_TEXT_METRICS km{}, vm{};
            if (kl) kl->GetMetrics(&km);
            if (vl) vl->GetMetrics(&vm);
            float rh = std::max(kRowMinH, std::max(km.height, vm.height) + 6);
            D2D1_RECT_F rr = D2D1::RectF(kPad - 6, y, W - kPad + 6, y + rh);
            int hit = (int)infoHits_.size();
            infoHits_.push_back({rr, si, ri});
            if (y + rh >= 0 && y <= H) {
                if (hit == infoSel_) p.FillRound(rr, ui::Tok::RadiusSm, theme_.selection);
                else if (hit == infoHover_) p.FillRound(rr, ui::Tok::RadiusSm, theme_.subtleHover);
                bool link = !row.link.empty();
                if (kl) dc->DrawTextLayout(D2D1::Point2F(kPad, y + 3), kl.Get(), p.Brush(theme_.textDim));
                if (vl) {
                    if (link && hit == infoHover_) vl->SetUnderline(TRUE, DWRITE_TEXT_RANGE{0, (UINT32)row.value.size()});
                    dc->DrawTextLayout(D2D1::Point2F(valX, y + 3), vl.Get(), p.Brush(link ? theme_.accent : theme_.text));
                }
            }
            y += rh + 2;
        }
    }
    infoContentH_ = y + infoScroll_ + ui::Tok::S3;
    // thin scroll indicator when the sections don't fit
    if (infoContentH_ > H + 1) {
        float th = std::max(24.f, H * H / infoContentH_);
        float ty = (H - th) * (infoScroll_ / std::max(1.f, infoContentH_ - H));
        p.ScrollThumb(D2D1::RectF(W - 12, ty + 2, W, ty + th - 2), false);
    }
    if (fade) dc->PopLayer();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    // hairline between the content and the panel
    dc->FillRectangle(D2D1::RectF(0, 0, 1.f / scale_, H), p.Brush(theme_.border));
    KeepShot(infoSurf_);
    if (dc->EndDraw() == D2DERR_RECREATE_TARGET) { infoSurf_ = {}; InvalidateRect(info_, nullptr, FALSE); }
}

void PreviewHost::DescribeInfo(std::vector<ui::Node>& out) const {
    if (!infoOpen_) return;
    RECT rc{};
    GetClientRect(info_, &rc);
    int last = -1;
    for (int i = 0; i < (int)infoHits_.size(); ++i) {
        const auto& h = infoHits_[i];
        if (h.sec >= (int)info_s_.size() || (h.sec >= 0 && h.row >= (int)info_s_[h.sec].rows.size())) break;
        ui::Node n;
        n.rect = ui::NodeRect(h.rc, scale_);
        n.hidden = n.rect.bottom <= 0 || n.rect.top >= rc.bottom;
        if (h.sec >= 0 && h.sec != last) {
            ui::Node t = n;
            t.id = 5000 + h.sec;
            t.name = info_s_[h.sec].title;
            t.heading = 2;
            t.rect.bottom = t.rect.top;
            t.rect.top -= LONG(28 * scale_);
            out.push_back(std::move(t));
            last = h.sec;
        }
        n.id = i + 1;
        if (h.sec < 0) { n.role = ui::NodeRole::Button; n.name = infoAdv_ ? L"Hide advanced" : L"Show advanced"; }
        else {
            const InfoRow& r = info_s_[h.sec].rows[h.row];
            n.role = r.link.empty() ? ui::NodeRole::Text : ui::NodeRole::Link;
            n.name = r.key + L": " + r.value;
        }
        n.focused = i == infoSel_ && GetFocus() == info_;
        out.push_back(std::move(n));
    }
}

void PreviewHost::InfoFocusRow(int hit) {
    if (infoHits_.empty()) return;
    infoSel_ = std::clamp(hit, 0, (int)infoHits_.size() - 1);
    RECT rc{};
    GetClientRect(info_, &rc);
    const D2D1_RECT_F& r = infoHits_[infoSel_].rc;
    const float H = rc.bottom / scale_;
    if (r.top < ui::Tok::S3) infoScroll_ += r.top - (infoSel_ == 0 ? 40.f : ui::Tok::S3);
    else if (r.bottom > H - ui::Tok::S3) infoScroll_ += r.bottom - H + ui::Tok::S3;
    infoScroll_ = std::clamp(infoScroll_, 0.f, std::max(0.f, infoContentH_ - H));
    InvalidateRect(info_, nullptr, FALSE);
}

int PreviewHost::InfoHitAt(D2D1_POINT_2F pt) const {
    for (int i = 0; i < (int)infoHits_.size(); ++i)
        if (ui::InRect(infoHits_[i].rc, pt)) return i;
    return -1;
}

std::wstring PreviewHost::InfoRowText(int hit, bool withKey) const {
    if (hit < 0 || hit >= (int)infoHits_.size()) return {};
    const auto& h = infoHits_[hit];
    if (h.sec < 0 || h.sec >= (int)info_s_.size() || h.row < 0 || h.row >= (int)info_s_[h.sec].rows.size()) return {};
    const InfoRow& r = info_s_[h.sec].rows[h.row];
    return withKey ? r.key + L": " + r.value : r.value;
}

std::wstring PreviewHost::InfoAllText() const {
    // Everything, the advanced sections too (collapsed or not), under an "Advanced" line.
    std::wstring s;
    bool adv = false;
    for (auto& sec : info_s_) {
        if (!s.empty()) s += L"\r\n";
        if (sec.advanced && !adv) { adv = true; s += L"Advanced\r\n\r\n"; }
        s += sec.title + L"\r\n";
        for (auto& r : sec.rows) s += L"  " + r.key + L": " + r.value + L"\r\n";
    }
    return s;
}

void PreviewHost::ToggleInfoAdvanced() {
    if (!infoOpen_) {   // the shortcut opens the panel already expanded
        infoAdv_ = true;
        if (!testMode_) CfgSetInt(L"info.advanced", 1);
        ToggleInfo();
        return;
    }
    infoAdv_ = !infoAdv_;
    if (!testMode_) CfgSetInt(L"info.advanced", infoAdv_ ? 1 : 0);   // remembered (tests never write settings)
    infoSel_ = -1;
    RebuildInfo();   // previewers start their lazy advanced work now (IHost::InfoAdvancedShown)
    if (scriptOut) scriptOut(infoAdv_ ? L"info advanced: expanded" : L"info advanced: collapsed");
}

void PreviewHost::InfoRowClicked(int hit) {
    if (hit < 0 || hit >= (int)infoHits_.size()) return;
    const auto& h = infoHits_[hit];
    if (h.sec < 0) { ToggleInfoAdvanced(); return; }   // the "Advanced" header
    const InfoRow& r = info_s_[h.sec].rows[h.row];
    if (!r.link.empty()) {
        if (scriptOut) scriptOut(L"info link: " + r.link);
        if (testMode_) return;
        if (IsUrl(r.link)) {
            ShellExecuteW(nullptr, L"open", r.link.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(r.link.c_str())) {
            SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);   // a path: show it selected in Explorer
            ILFree(pidl);
        }
        return;
    }
    infoSel_ = hit == infoSel_ ? -1 : hit;
    InvalidateRect(info_, nullptr, FALSE);
}

void PreviewHost::InfoContextMenu(POINT pt, int hit) {
    Menu m;
    bool row = hit >= 0 && hit < (int)infoHits_.size() && infoHits_[hit].sec >= 0;
    if (row) {
        m.Add(kMenuHostBase + 900, L"Copy value");
        m.Add(kMenuHostBase + 901, L"Copy row");
        m.Separator();
    }
    m.Add(kMenuHostBase + 902, L"Copy all");
    m.Separator();
    bool anyAdv = std::any_of(info_s_.begin(), info_s_.end(), [](const InfoSection& s) { return s.advanced; });
    m.Add(kMenuHostBase + 904, L"Show advanced info", keys::First(L"info.advanced"), anyAdv, infoAdv_);
    m.Add(kMenuHostBase + 903, L"Hide info panel", keys::First(L"info.toggle"));
    UINT id = m.Show(hwnd_, pt);
    if (id == kMenuHostBase + 900) CopyText(InfoRowText(hit, false));
    else if (id == kMenuHostBase + 901) CopyText(InfoRowText(hit, true));
    else if (id == kMenuHostBase + 902) CopyText(InfoAllText());
    else if (id == kMenuHostBase + 903) ToggleInfo();
    else if (id == kMenuHostBase + 904) ToggleInfoAdvanced();
    if (id >= kMenuHostBase + 900 && id <= kMenuHostBase + 902) SetStatusNote(L"Copied");
}

LRESULT PreviewHost::OnInfo(UINT m, WPARAM w, LPARAM l) {
    HWND h = info_;
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        PaintInfo();
        EndPaint(h, &ps);
        ui::DescriptionChanged(h);
        return 0;
    }
    case WM_SETFOCUS:   // F6
        if (infoSel_ < 0) InfoFocusRow(0);
        return 0;
    case WM_KEYDOWN: {
        const bool plain = GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_SHIFT) >= 0;
        const int n = (int)infoHits_.size();
        if (plain && n) switch (w) {
        case VK_UP: InfoFocusRow(infoSel_ - 1); return 0;
        case VK_DOWN: InfoFocusRow(infoSel_ + 1); return 0;
        case VK_HOME: InfoFocusRow(0); return 0;
        case VK_END: InfoFocusRow(n - 1); return 0;
        case VK_ESCAPE: infoSel_ = -1; SetFocus(hwnd_); InvalidateRect(h, nullptr, FALSE); return 0;
        case VK_RETURN: case VK_SPACE:
            if (infoSel_ >= 0 && infoSel_ < n) {
                const auto hit = infoHits_[infoSel_];
                if (hit.sec < 0) { const int at = infoSel_; ToggleInfoAdvanced(); infoSel_ = at; }
                else if (!info_s_[hit.sec].rows[hit.row].link.empty()) InfoRowClicked(infoSel_);
                else { CopyText(InfoRowText(infoSel_, false)); SetStatusNote(L"Copied"); }
            }
            return 0;
        }
        return SendMessageW(hwnd_, m, w, l);
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (infoSurf_.rt) infoSurf_.rt->Resize(D2D1::SizeU(std::max(1, (int)LOWORD(l)), std::max(1, (int)HIWORD(l))));
        return 0;
    case WM_MOUSEMOVE: {
        if (!infoTracking_) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            infoTracking_ = true;
        }
        int hit = InfoHitAt(ToDip(l));
        if (hit != infoHover_) { infoHover_ = hit; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE:
        infoTracking_ = false;
        if (infoHover_ >= 0) { infoHover_ = -1; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && infoHover_ >= 0 && infoHover_ < (int)infoHits_.size()) {
            const auto& hh = infoHits_[infoHover_];
            if (hh.sec >= 0 && !info_s_[hh.sec].rows[hh.row].link.empty()) { SetCursor(LoadCursor(nullptr, IDC_HAND)); return TRUE; }
        }
        break;
    case WM_LBUTTONUP:
        InfoRowClicked(InfoHitAt(ToDip(l)));
        return 0;
    case WM_RBUTTONUP: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        int hit = InfoHitAt(ToDip(l));
        ClientToScreen(h, &pt);
        InfoContextMenu(pt, hit);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        RECT rc;
        GetClientRect(h, &rc);
        float viewH = rc.bottom / scale_;
        float maxScroll = std::max(0.f, infoContentH_ - viewH);
        float s = std::clamp(infoScroll_ - GET_WHEEL_DELTA_WPARAM(w) / float(WHEEL_DELTA) * kScrollStep, 0.f, maxScroll);
        if (s != infoScroll_) { infoScroll_ = s; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace glimpse
